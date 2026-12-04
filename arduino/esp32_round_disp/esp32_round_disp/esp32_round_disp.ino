// ═══════════════════════════════════════════════════════════════
//  Project Argus — ESP32 Round Disp (ESP32-2424S012C-I)
//
//  All-in-one round display module: ESP32-C3-MINI + 1.28" GC9A01
//  240×240 IPS LCD on the same PCB (no breadboard SPI).
//
//  Same STATUS / SET-command protocol as the other variants — the
//  Electron app works unchanged.
//
//  ── Onboard wiring (already on PCB) ──────────────────────────
//    GC9A01 LCD — MOSI=7 SCK=6 DC=2 CS=10 RST=tied BL=3
//    CST816S touch — SDA=4 SCL=5 INT=0 RST=1
//
//  ── Screens (swipe left/right to cycle) ──────────────────────
//    WEATHER  ←  RADAR (boot)  →  CLOCK
//    Taps on the radar: top half = snooze, bottom half = arm/disarm.
//    A new threat while armed jumps back to the radar.
//
//  ── External wiring — HLK-LD2450 radar (4-pin connector) ─────
//    LD2450 VCC  → 3.3V or 5V depending on your wiring/source
//                  (datasheet specifies 5V; works at 3.3V on some units)
//    LD2450 GND  → GND
//    LD2450 TX   → board "RX" pad on the 4-pin connector  (GPIO 20)
//    LD2450 RX   → board "TX" pad on the 4-pin connector  (GPIO 21)
//
//  ── Arduino IDE setup ────────────────────────────────────────
//    Board Manager : "esp32" by Espressif Systems v3.0 OR NEWER
//    Board         : "ESP32C3 Dev Module"
//    USB CDC On Boot: "Enabled"
//    Libraries     : LovyanGFX
// ═══════════════════════════════════════════════════════════════

#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <EEPROM.h>
#include <Wire.h>

// CST816S touch — talked to directly via Wire; LovyanGFX's driver
// doesn't always init this chip on these boards.
#define TOUCH_SDA   4
#define TOUCH_SCL   5
#define TOUCH_INT   0
#define TOUCH_RST   1
#define CST816S_ADDR 0x15

// ── Pins ──────────────────────────────────────────────────────
#define BL_PIN      3      // LCD backlight (PWM)

// LD2450 UART — see board-label note in the C6 sketch.  Board pad "TX"
// (GPIO 21, U0TXD) is the board's transmit; pad "RX" (GPIO 20, U0RXD)
// is the board's receive.  After crossing TX↔RX between board ↔ radar,
// our firmware reads on GPIO 20 and writes on GPIO 21.
#define LD_RX       20     // Serial1 RX  ← LD2450 TX  (board pad "RX")
#define LD_TX       21     // Serial1 TX  → LD2450 RX  (board pad "TX")

// ── EEPROM ────────────────────────────────────────────────────
#define EEPROM_SIZE  16
const int ADDR_COOL      = 0;
const int ADDR_LOCKDLY   = 2;
const int ADDR_MAXRANGE  = 4;
const int ADDR_LOCKEN    = 6;
const int ADDR_ENABLED   = 7;
const int ADDR_MAXX      = 8;
const int ADDR_SNOOZEDUR = 10;  // uint16 — snooze duration (seconds)
const int ADDR_FONT      = 12;  // uint8  — UI font index (app sets via SET FONT)
const int ADDR_FONTSCALE = 13;  // uint8  — UI font size percent (SET FONTSCALE)

// ── Settings ─────────────────────────────────────────────────
uint16_t cooldownSec  = 5;
uint16_t lockDelaySec = 30;
uint16_t maxRangeMm   = 2000;
uint16_t maxXMm       = 2000;
bool     lockEnabled  = false;
bool     enabled      = true;
uint16_t snoozeDurSec = 300;    // tap-to-snooze duration — app sets via SET SNOOZEDUR

// ── Selectable UI font (prominent text) — app picks via SET FONT ──
// All bundled LovyanGFX fonts; index persisted in EEPROM.  Used for the
// header, mode label, clock AM/PM/date/status and weather temp.  The big
// clock digits use their own CLOCK_FONT; tiny ring labels stay default.
const lgfx::IFont* const UI_FONTS[] = {
  &fonts::FreeSansBold12pt7b,   // 0 — clean bold
  &fonts::FreeSans12pt7b,       // 1 — clean sans
  &fonts::Orbitron_Light_24,    // 2 — futuristic / techy (default)
  &fonts::FreeSerif12pt7b,      // 3 — elegant serif
  &fonts::DejaVu18,             // 4 — neutral, high legibility
};
// Per-font base render scale (LovyanGFX supports fractional sizes).
// Orbitron only ships at 24/32px, so render it at ~0.875× (~21px) — split
// between its native 24px and the others' ~17px.
const float UI_FONT_SCALE[] = { 1.0f, 1.0f, 0.875f, 1.0f, 1.0f };
const uint8_t UI_FONT_COUNT = 5;
uint8_t uiFontIdx = 2;          // default: Orbitron

// User-facing size multiplier on top of the per-font base (SET FONTSCALE,
// percent).  Effective size = UI_FONT_SCALE[font] * fontScalePct/100.
uint8_t fontScalePct = 100;
static inline float uiScale() { return UI_FONT_SCALE[uiFontIdx] * (fontScalePct / 100.0f); }

// ── Snooze state ─────────────────────────────────────────────
// While snoozed the firmware keeps streaming STATUS (with a snooze=
// countdown field) so the app still shows the radar — the app just
// suppresses trigger actions until the countdown hits 0.
unsigned long snoozeUntil = 0;        // millis() deadline; 0 = not snoozed

uint16_t snoozeRemainSec() {
  if (snoozeUntil == 0) return 0;
  long diff = (long)(snoozeUntil - millis());
  if (diff <= 0) { snoozeUntil = 0; return 0; }
  return (uint16_t)((diff + 999) / 1000);
}

// ── Clock (synced from the app via SET TIME) ─────────────────
// Extended format: SET TIME <h24>,<m>[,<month1-12>,<day>,<dow0-6>]
// Date fields are optional for backward compatibility.
int8_t        clkH      = -1;         // -1 = never synced, clock hidden
int8_t        clkM      = 0;
int8_t        clkMo     = 0;          // 1-12; 0 = date unknown
int8_t        clkDay    = 0;
int8_t        clkDow    = 0;          // 0 = Sunday
unsigned long clkSyncMs = 0;          // millis() at last sync
const unsigned long CLK_STALE_MS = 2UL * 60UL * 60UL * 1000UL;  // 2 h without sync → gray clock

// ── Target trails — last few smoothed positions per slot ─────
#define TRAIL_LEN 4
float   trailX[3][TRAIL_LEN];         // mm coords, index 0 = oldest
float   trailY[3][TRAIL_LEN];
uint8_t trailN[3] = {0, 0, 0};        // valid entries per slot

// ── Threat pulse + tap-zone hints + sweep ────────────────────
unsigned long threatSinceMs = 0;      // when activeCount first hit 2+ (0 = no threat)
unsigned long hintUntilMs   = 0;      // show tap-zone hints until this time
const unsigned long THREAT_PULSE_MS = 2000;  // pulse the red theme this long
#define RIPPLE_PERIOD_MS 4200         // one ping expanding from sensor to edge (slower = calmer)
#define RIPPLE_COUNT      3           // staggered concurrent ripples

// Scale an RGB565 colour by num/den — used for trail fade and pulse dim.
uint16_t dimColor(uint16_t c, uint8_t num, uint8_t den) {
  uint16_t r = ((c >> 11) & 0x1F) * num / den;
  uint16_t g = ((c >> 5)  & 0x3F) * num / den;
  uint16_t b = ( c        & 0x1F) * num / den;
  return (r << 11) | (g << 5) | b;
}

// ── Idle tracking — drives the clock face and backlight dim ──
unsigned long lastPresenceMs = 0;     // last target seen OR screen touched
bool          blDimmed       = false;
const unsigned long IDLE_CLOCK_MS = 60000;    // 1 min empty → show clock
const unsigned long IDLE_DIM_MS   = 300000;   // 5 min empty → dim backlight
#define BL_FULL 200
#define BL_DIM   30

// ── Swipeable screens ────────────────────────────────────────
// Ring order: WEATHER ← RADAR → CLOCK.  Swiping right steps forward
// (radar → clock → weather → radar), swiping left steps back
// (radar → weather → clock → radar).  Boots on the radar.
enum Screen : uint8_t { SCR_RADAR = 0, SCR_CLOCK = 1, SCR_WEATHER = 2 };
#define SCREEN_COUNT 3
uint8_t curScreen = SCR_RADAR;
int8_t  slideDir  = 0;                // set on swipe: next frame slides in from this side
#define SWIPE_MIN_PX 45               // horizontal travel needed to count as a swipe

// ── LD2450 frame ─────────────────────────────────────────────
const int FRAME_LEN = 30;
uint8_t   frameBuf[FRAME_LEN];
int       frameIdx  = 0;

struct Target {
  int16_t x, y, speed;
  bool    valid;
};
Target targets[3];
int    activeCount = 0;

// Per-slot smoothed positions for on-screen dots (raw goes out via STATUS).
float smoothX[3] = {0, 0, 0};
float smoothY[3] = {0, 0, 0};
bool  smoothInit[3] = {false, false, false};
const float SMOOTH_ALPHA = 0.20f;

// ── Non-blocking serial command buffer ───────────────────────
char    cmdBuf[64];
uint8_t cmdIdx = 0;

// ── Timing ───────────────────────────────────────────────────
unsigned long statusTimer = 0;
const unsigned long STATUS_WATCHDOG_MS = 150;

// ── Diagnostics (visible on screen) ──────────────────────────
uint32_t      ld_bytes_total = 0;
uint32_t      ld_frames_ok   = 0;
unsigned long lastByteMs     = 0;
uint32_t      touch_count    = 0;     // how many times getTouch() returned true
int16_t       touch_last_x   = 0;
int16_t       touch_last_y   = 0;

// ── Weather widget — pushed by the Electron app ──────────────
//   Command: SET WEATHER <code>,<temp>,<unit>
//     code: 0 sunny, 1 partly cloudy, 2 cloudy, 3 rain, 4 snow,
//           5 thunder, 6 fog, 7 clear night, 8 cloudy night
//     temp: digits only (no degree symbol — that's drawn by the firmware)
//     unit: single char, 'F' or 'C'
//   e.g. SET WEATHER 0,72,F
uint8_t  weatherCode        = 0;
char     weatherTempStr[8]  = "";   // digits only, e.g. "72"
char     weatherUnit        = 'F';
bool     weatherSet         = false;

// ── LovyanGFX panel — GC9A01 240×240 IPS, no touch (manual via Wire) ─
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_GC9A01  _panel;
  lgfx::Bus_SPI       _bus;
public:
  LGFX(void) {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = SPI2_HOST;
      cfg.spi_mode    = 0;
      cfg.freq_write  = 40000000;
      cfg.spi_3wire   = true;
      cfg.use_lock    = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk    = 6;
      cfg.pin_mosi    = 7;
      cfg.pin_miso    = -1;
      cfg.pin_dc      = 2;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs        = 10;
      cfg.pin_rst       = -1;       // tied to MCU reset on this board
      cfg.pin_busy      = -1;
      cfg.panel_width   = 240;
      cfg.panel_height  = 240;
      cfg.offset_x      = 0;
      cfg.offset_y      = 0;
      cfg.invert        = true;     // IPS panel
      cfg.rgb_order     = false;    // this board's GC9A01 is BGR-ordered
      cfg.bus_shared    = false;
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

LGFX        tft;
LGFX_Sprite fb(&tft);

// ── Colours (standard RGB565) ────────────────────────────────
#define C_BG          0x0000
#define C_TEXT        0xC618

// Three themes — the whole UI flips colour based on state:
//   GREEN  = disarmed (touch toggled off, no app traffic going out)
//   BLUE   = armed, area clear or 1 target
//   RED    = armed, 2+ targets (threat)

// Green theme — disarmed (calm/safe)
#define C_GREEN_ARC    0x05E0   // medium green arcs
#define C_GREEN_LINE   0x0240   // dim green centre line
#define C_GREEN_SENSOR 0x07E0   // bright green sensor dot
#define C_GREEN_DOT    0x07E0   // target dots also green (not actively armed)

// Blue theme — armed, no threat
#define C_BLUE_ARC    0x04BF    // medium blue, slight cyan tint
#define C_BLUE_LINE   0x000F    // dim blue
#define C_BLUE_SENSOR 0x07FF    // bright cyan sensor dot
#define C_TARGET_DOT  0x07E0    // single-target green

// Red theme — threat alert
#define C_RED_ARC     0xF800    // full red
#define C_RED_LINE    0x7800    // dim red
#define C_RED_SENSOR  0xFFE0    // yellow sensor dot
#define C_RED_DOT     0xF800    // multi-target red

// Amber theme — snoozed (armed but triggers paused, countdown showing)
#define C_AMB_ARC     0xFC60    // amber/orange arcs
#define C_AMB_LINE    0x7A20    // dim amber centre line
#define C_AMB_SENSOR  0xFFE0    // yellow sensor dot
#define C_AMB_DOT     0x07E0    // target dots stay green while snoozed

// ── Radar geometry (240×240 round) ───────────────────────────
#define SCREEN_W   240
#define SCREEN_H   240
#define RADAR_CX   120
#define RADAR_SY   228
#define RADAR_R    210
#define RADAR_ARCS   4
#define DOT_R        6

// ─────────────────────────────────────────────────────────────

void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println("[Argus] Project Argus (round display) starting...");

  pinMode(BL_PIN, OUTPUT);
  analogWrite(BL_PIN, 200); // ~80% brightness

  Serial.println("[SG] init display...");
  tft.init();
  //tft.setRotation(2);   // USB connector on the right side of the device
  tft.fillScreen(C_BG);

  fb.setColorDepth(16);
  if (!fb.createSprite(SCREEN_W, SCREEN_H)) {
    Serial.println("[SG] sprite alloc failed — falling back to direct draw");
  }

  // ── CST816S touch — manual init ────────────────────────────
  pinMode(TOUCH_RST, OUTPUT);
  digitalWrite(TOUCH_RST, LOW);
  delay(20);
  digitalWrite(TOUCH_RST, HIGH);
  delay(100);                         // chip needs ~50 ms to come out of reset
  pinMode(TOUCH_INT, INPUT_PULLUP);
  Wire.begin(TOUCH_SDA, TOUCH_SCL, 400000);

  // I²C bus scan — prints any addresses that ACK
  Serial.println("[i2c] scanning bus...");
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf("[i2c]   device at 0x%02X\n", addr);
    }
  }
  Serial.println("[i2c] scan done");

  Serial1.begin(256000, SERIAL_8N1, LD_RX, LD_TX);
  EEPROM.begin(EEPROM_SIZE);
  memset(targets, 0, sizeof(targets));
  loadSettings();
  // ── Boot splash — Argus radar-eye for ~5 s ───────────────────
  // Runs after init so the device is live the moment it clears.  Any
  // serial commands that arrive during the splash buffer in the USB CDC
  // RX FIFO and are processed once loop() starts.
  {
    unsigned long t0 = millis();
    while (millis() - t0 < 5000) {
      drawSplash((millis() - t0) / 5000.0f);
      delay(33);   // ~30 fps
    }
  }

  lastPresenceMs = millis();   // treat boot as activity — full brightness, radar view
  hintUntilMs    = millis() + 4000;  // show tap-zone hints briefly on boot

  // Note: configLD2450() is intentionally NOT called.  The newer LD2450
  // firmware revisions default to multi-target tracking already, and the
  // legacy enter-config / multi-target / exit-config sequence appears to
  // put the new firmware into a state where it stops emitting frames.
  // Leaving the radar at its power-on defaults works perfectly.
  Serial.println("[SG] ready");
}

void loop() {
  unsigned long now = millis();

  readLD2450();
  handleSerial();
  handleTouch(now);

  if (now - statusTimer >= STATUS_WATCHDOG_MS) {
    statusTimer = now;
    sendStatus();
  }

  // Backlight auto-dim: fade down after IDLE_DIM_MS with nobody around,
  // restore instantly when a target appears or the screen is touched.
  bool idleDim = (now - lastPresenceMs) > IDLE_DIM_MS;
  if (idleDim != blDimmed) {
    blDimmed = idleDim;
    analogWrite(BL_PIN, blDimmed ? BL_DIM : BL_FULL);
  }

  // Refresh display at ~10 fps — keeps the sweep line and pulse smooth.
  // Full-frame sprite push is ~25 ms over 40 MHz SPI, well within budget.
  static unsigned long lastDraw = 0;
  if (now - lastDraw > 100) {
    lastDraw = now;
    drawDisplay();
  }
}

// ── Display dispatcher ───────────────────────────────────────
// Renders the current screen into the sprite, then pushes it.  The radar
// screen still falls back to the clock face when the room has been empty
// for IDLE_CLOCK_MS.  After a swipe the new screen slides in over the old.
void drawDisplay() {
  unsigned long now = millis();
  LovyanGFX *g = fb.getBuffer() ? (LovyanGFX *)&fb : (LovyanGFX *)&tft;

  if (curScreen == SCR_CLOCK) {
    drawClock(g);
  } else if (curScreen == SCR_WEATHER) {
    drawWeather(g);
  } else if ((now - lastPresenceMs) > IDLE_CLOCK_MS && activeCount == 0 && clkH >= 0) {
    drawClock(g);
  } else {
    drawRadar(g);
  }
  drawPageDots(g);

  if (!fb.getBuffer()) { slideDir = 0; return; }
  if (slideDir != 0) {
    // Push the finished frame at shrinking offsets — the panel keeps the
    // old screen's pixels wherever the sprite hasn't reached yet.
    static const int16_t STEPS[] = { 160, 96, 48, 18 };
    for (int16_t s : STEPS) fb.pushSprite(slideDir * s, 0);
    slideDir = 0;
  }
  fb.pushSprite(0, 0);
}

// Step to the next/previous screen.  dir = +1 for a right swipe,
// -1 for a left swipe.
void changeScreen(int8_t dir) {
  curScreen = (uint8_t)((curScreen + SCREEN_COUNT + dir) % SCREEN_COUNT);
  slideDir  = (int8_t)-dir;           // right swipe → content enters from the left
  drawDisplay();
}

// Three small dots along the bottom edge — which screen is showing.
// Left-to-right order matches the swipe ring: weather, radar, clock.
void drawPageDots(LovyanGFX *g) {
  static const uint8_t ORDER[SCREEN_COUNT] = { SCR_WEATHER, SCR_RADAR, SCR_CLOCK };
  for (int i = 0; i < SCREEN_COUNT; i++) {
    int x = RADAR_CX + (i - 1) * 12;
    if (ORDER[i] == curScreen) g->fillCircle(x, 234, 3, C_TEXT);
    else                       g->drawCircle(x, 234, 2, dimColor(C_TEXT, 1, 2));
  }
}

// Current time derived from the last SET TIME sync + elapsed millis.
void currentTime(int &h, int &m) {
  unsigned long elapsedMin = (millis() - clkSyncMs) / 60000UL;
  unsigned long total = (unsigned long)clkH * 60 + clkM + elapsedMin;
  h = (int)((total / 60) % 24);
  m = (int)(total % 60);
}

// ── LD2450 startup: enable multi-target mode ─────────────────
void configLD2450() {
  delay(2000);
  for (int pass = 0; pass < 2; pass++) {
    uint8_t enterCfg[] = {0xFD,0xFC,0xFB,0xFA, 0x04,0x00, 0xFF,0x00,0x01,0x00, 0x04,0x03,0x02,0x01};
    Serial1.write(enterCfg, sizeof(enterCfg));
    delay(300);
    uint8_t multiTgt[] = {0xFD,0xFC,0xFB,0xFA, 0x02,0x00, 0x90,0x00, 0x04,0x03,0x02,0x01};
    Serial1.write(multiTgt, sizeof(multiTgt));
    delay(300);
    uint8_t exitCfg[]  = {0xFD,0xFC,0xFB,0xFA, 0x02,0x00, 0xFE,0x00, 0x04,0x03,0x02,0x01};
    Serial1.write(exitCfg, sizeof(exitCfg));
    delay(500);
    while (Serial1.available()) Serial1.read();
  }
}

void readLD2450() {
  while (Serial1.available()) {
    uint8_t b = Serial1.read();
    ld_bytes_total++;
    lastByteMs = millis();
    if (frameIdx == 0 && b != 0xAA) continue;
    if (frameIdx == 1 && b != 0xFF) { frameIdx = 0; continue; }
    if (frameIdx == 2 && b != 0x03) { frameIdx = 0; continue; }
    if (frameIdx == 3 && b != 0x00) { frameIdx = 0; continue; }
    frameBuf[frameIdx++] = b;
    if (frameIdx == FRAME_LEN) {
      frameIdx = 0;
      if (frameBuf[28] == 0x55 && frameBuf[29] == 0xCC) {
        ld_frames_ok++;
        parseFrame();
        sendStatus();
        statusTimer = millis();
      }
    }
  }
}

static int16_t decodeSM(uint16_t raw) {
  int16_t mag = (int16_t)(raw & 0x7FFF);
  return (raw & 0x8000) ? -mag : mag;
}

void parseFrame() {
  activeCount = 0;
  for (int i = 0; i < 3; i++) {
    int      base = 4 + i * 8;
    uint16_t rawX = (uint16_t)(frameBuf[base]   | (frameBuf[base+1] << 8));
    uint16_t rawY = (uint16_t)(frameBuf[base+2] | (frameBuf[base+3] << 8));
    uint16_t rawS = (uint16_t)(frameBuf[base+4] | (frameBuf[base+5] << 8));
    targets[i].x     = decodeSM(rawX);
    targets[i].y     = (int16_t)(rawY & 0x7FFF);
    targets[i].speed = decodeSM(rawS);
    targets[i].valid = (rawX != 0 || rawY != 0)
                       && targets[i].y <= (int16_t)maxRangeMm
                       && targets[i].y > 0
                       && abs(targets[i].x) <= (int16_t)maxXMm;
    if (targets[i].valid) activeCount++;

    if (targets[i].valid) {
      if (smoothInit[i]) {
        smoothX[i] = SMOOTH_ALPHA * targets[i].x + (1.0f - SMOOTH_ALPHA) * smoothX[i];
        smoothY[i] = SMOOTH_ALPHA * targets[i].y + (1.0f - SMOOTH_ALPHA) * smoothY[i];
      } else {
        smoothX[i]    = targets[i].x;
        smoothY[i]    = targets[i].y;
        smoothInit[i] = true;
      }
      // Push the new smoothed position onto this slot's trail
      if (trailN[i] < TRAIL_LEN) {
        trailX[i][trailN[i]] = smoothX[i];
        trailY[i][trailN[i]] = smoothY[i];
        trailN[i]++;
      } else {
        for (int k = 0; k < TRAIL_LEN - 1; k++) {
          trailX[i][k] = trailX[i][k + 1];
          trailY[i][k] = trailY[i][k + 1];
        }
        trailX[i][TRAIL_LEN - 1] = smoothX[i];
        trailY[i][TRAIL_LEN - 1] = smoothY[i];
      }
    } else {
      smoothInit[i] = false;
      trailN[i]     = 0;
    }
  }
  if (activeCount > 0) lastPresenceMs = millis();

  // Track when a threat (2+ targets) starts, for the pulse animation
  if (activeCount >= 2) {
    if (threatSinceMs == 0) {
      threatSinceMs = millis();
      // A new threat while armed always pulls the view back to the radar
      if (enabled && snoozeRemainSec() == 0) curScreen = SCR_RADAR;
    }
  } else {
    threatSinceMs = 0;
  }

  drawDisplay();
}

void sendStatus() {
  // When disarmed, stay silent — no STATUS frames go to the app, so
  // the desktop never gets a count > 0 and won't lock the screen.
  // The OK:DISABLED / OK:ENABLED acks still fire on toggle so the app
  // knows the state change happened.
  if (!enabled) return;
  Serial.print("STATUS:");
  Serial.print("count=");    Serial.print(activeCount);
  Serial.print(",enabled="); Serial.print(enabled ? 1 : 0);
  Serial.print(",locken=");  Serial.print(lockEnabled ? 1 : 0);
  Serial.print(",cool=");    Serial.print(cooldownSec);
  Serial.print(",lockdly="); Serial.print(lockDelaySec);
  Serial.print(",maxrange=");Serial.print(maxRangeMm);
  Serial.print(",maxx=");    Serial.print(maxXMm);
  Serial.print(",snooze=");  Serial.print(snoozeRemainSec());
  for (int i = 0; i < 3; i++) {
    Serial.print(",t"); Serial.print(i); Serial.print("x=");
    Serial.print(targets[i].valid ? targets[i].x : 0);
    Serial.print(",t"); Serial.print(i); Serial.print("y=");
    Serial.print(targets[i].valid ? targets[i].y : 0);
    Serial.print(",t"); Serial.print(i); Serial.print("s=");
    Serial.print(targets[i].valid ? targets[i].speed : 0);
  }
  Serial.println();
}

void handleSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (cmdIdx > 0) { cmdBuf[cmdIdx] = '\0'; processCommand(cmdBuf); cmdIdx = 0; }
    } else if (cmdIdx < (uint8_t)(sizeof(cmdBuf) - 1)) {
      cmdBuf[cmdIdx++] = c;
    }
  }
}

void processCommand(const char* cmd) {
  if (strncmp(cmd, "SET COOL ", 9) == 0) {
    uint16_t v = (uint16_t)atoi(cmd + 9);
    if (v >= 1 && v <= 300) {
      cooldownSec = v; EEPROM.put(ADDR_COOL, v); EEPROM.commit();
      Serial.println("OK:COOL=" + String(v));
    }
  } else if (strncmp(cmd, "SET LOCKDLY ", 12) == 0) {
    uint16_t v = (uint16_t)atoi(cmd + 12);
    if (v >= 5 && v <= 120) {
      lockDelaySec = v; EEPROM.put(ADDR_LOCKDLY, v); EEPROM.commit();
      Serial.println("OK:LOCKDLY=" + String(v));
    }
  } else if (strncmp(cmd, "SET MAXRANGE ", 13) == 0) {
    uint16_t v = (uint16_t)atoi(cmd + 13);
    if (v >= 500 && v <= 5000) {
      maxRangeMm = v; EEPROM.put(ADDR_MAXRANGE, v); EEPROM.commit();
      Serial.println("OK:MAXRANGE=" + String(v));
    }
  } else if (strncmp(cmd, "SET MAXX ", 9) == 0) {
    uint16_t v = (uint16_t)atoi(cmd + 9);
    if (v >= 200 && v <= 5000) {
      maxXMm = v; EEPROM.put(ADDR_MAXX, v); EEPROM.commit();
      Serial.println("OK:MAXX=" + String(v));
    }
  } else if (strncmp(cmd, "SET LOCKEN ", 11) == 0) {
    lockEnabled = atoi(cmd + 11) != 0;
    EEPROM.put(ADDR_LOCKEN, (uint8_t)lockEnabled); EEPROM.commit();
    Serial.println("OK:LOCKEN=" + String(lockEnabled ? 1 : 0));
  } else if (strcmp(cmd, "DEBUG") == 0) {
    for (int i = 0; i < 3; i++) {
      Serial.print("RAW t"); Serial.print(i);
      Serial.print(": x="); Serial.print(targets[i].x);
      Serial.print(" y=");  Serial.print(targets[i].y);
      Serial.print(" s=");  Serial.print(targets[i].speed);
      Serial.print(" valid="); Serial.println(targets[i].valid ? 1 : 0);
    }
    Serial.print("maxRange="); Serial.print(maxRangeMm);
    Serial.print(" maxX=");    Serial.println(maxXMm);
  } else if (strcmp(cmd, "ENABLE") == 0) {
    enabled = true; EEPROM.put(ADDR_ENABLED, (uint8_t)1); EEPROM.commit();
    Serial.println("OK:ENABLED");
  } else if (strcmp(cmd, "DISABLE") == 0) {
    enabled = false; EEPROM.put(ADDR_ENABLED, (uint8_t)0); EEPROM.commit();
    Serial.println("OK:DISABLED");
  } else if (strncmp(cmd, "SET SNOOZEDUR ", 14) == 0) {
    uint16_t v = (uint16_t)atoi(cmd + 14);
    if (v >= 10 && v <= 3600) {
      snoozeDurSec = v; EEPROM.put(ADDR_SNOOZEDUR, v); EEPROM.commit();
      Serial.println("OK:SNOOZEDUR=" + String(v));
    }
  } else if (strncmp(cmd, "SET TIME ", 9) == 0) {
    // Format: SET TIME <hour24>,<minute>[,<month>,<day>,<dow>]
    // e.g. SET TIME 14,32,6,12,4  (2:32 PM, June 12, Thursday)
    int h = atoi(cmd + 9);
    const char *c1 = strchr(cmd + 9, ',');
    if (c1 && h >= 0 && h <= 23) {
      int m = atoi(c1 + 1);
      if (m >= 0 && m <= 59) {
        clkH = (int8_t)h; clkM = (int8_t)m; clkSyncMs = millis();
        // Optional date fields
        const char *c2 = strchr(c1 + 1, ',');
        if (c2) {
          int mo = atoi(c2 + 1);
          const char *c3 = strchr(c2 + 1, ',');
          if (c3 && mo >= 1 && mo <= 12) {
            int d = atoi(c3 + 1);
            const char *c4 = strchr(c3 + 1, ',');
            if (c4 && d >= 1 && d <= 31) {
              int dow = atoi(c4 + 1);
              if (dow >= 0 && dow <= 6) {
                clkMo = (int8_t)mo; clkDay = (int8_t)d; clkDow = (int8_t)dow;
              }
            }
          }
        }
        // No OK reply — sent every minute, would spam the app log
      }
    }
  } else if (strncmp(cmd, "SET FONT ", 9) == 0) {
    int v = atoi(cmd + 9);
    if (v >= 0 && v < (int)UI_FONT_COUNT) {
      uiFontIdx = (uint8_t)v;
      EEPROM.put(ADDR_FONT, uiFontIdx); EEPROM.commit();
      Serial.println("OK:FONT=" + String(v));
    }
  } else if (strncmp(cmd, "SET FONTSCALE ", 14) == 0) {
    int v = atoi(cmd + 14);
    if (v >= 50 && v <= 200) {
      fontScalePct = (uint8_t)v;
      EEPROM.put(ADDR_FONTSCALE, fontScalePct); EEPROM.commit();
      Serial.println("OK:FONTSCALE=" + String(v));
    }
  } else if (strcmp(cmd, "SNOOZE") == 0) {
    snoozeUntil = millis() + (unsigned long)snoozeDurSec * 1000UL;
    Serial.println("OK:SNOOZE=" + String(snoozeDurSec));
  } else if (strcmp(cmd, "UNSNOOZE") == 0) {
    snoozeUntil = 0;
    Serial.println("OK:SNOOZE=0");
  } else if (strncmp(cmd, "SET WEATHER ", 12) == 0) {
    // Format: SET WEATHER <code>,<temp>,<unit>    e.g. SET WEATHER 0,72,F
    const char *p  = cmd + 12;
    int code       = atoi(p);
    const char *c1 = strchr(p, ',');               // after code
    if (c1 && code >= 0 && code <= 8) {
      const char *tempPart = c1 + 1;
      const char *c2 = strchr(tempPart, ',');       // after temp
      int n = c2 ? (int)(c2 - tempPart) : (int)strlen(tempPart);
      if (n > (int)sizeof(weatherTempStr) - 1) n = sizeof(weatherTempStr) - 1;
      strncpy(weatherTempStr, tempPart, n);
      weatherTempStr[n] = '\0';
      weatherCode = (uint8_t)code;
      weatherUnit = (c2 && c2[1]) ? c2[1] : 'F';    // default F if unit omitted
      weatherSet  = true;
      Serial.print("OK:WEATHER ");
      Serial.print(weatherTempStr); Serial.println(weatherUnit);
    }
  }
}

// ── Touch — manual CST816S read via Wire ────────────────────
// Register layout (CST816S):
//   0x01: gesture id        (0x01 up, 0x02 down, 0x03 left, 0x04 right,
//                            0x05 single tap, 0x0B double tap, 0x0C long press)
//   0x02: number of points  (0 = no touch, 1+ = touched)
//   0x03: x high (top 4 bits in lower nibble)
//   0x04: x low
//   0x05: y high (top 4 bits in lower nibble)
//   0x06: y low
#define GEST_SWIPE_LEFT  0x03
#define GEST_SWIPE_RIGHT 0x04

// `gest` receives the gesture register on every INT-gated read —
// including the finger-up report, which has no touch points.
bool readCST816S(uint16_t &x, uint16_t &y, uint8_t &gest) {
  gest = 0;
  // The CST816S pulls INT LOW only when there's a fresh touch event.
  // Reading I²C anytime else returns stale or noisy data → ghost taps.
  if (digitalRead(TOUCH_INT) != LOW) return false;

  Wire.beginTransmission(CST816S_ADDR);
  Wire.write(0x01);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)CST816S_ADDR, (uint8_t)6) != 6) return false;
  uint8_t buf[6];
  for (int i = 0; i < 6; i++) buf[i] = Wire.read();
  gest = buf[0];
  uint8_t points = buf[1];
  if (points == 0) return false;
  x = ((buf[2] & 0x0F) << 8) | buf[3];
  y = ((buf[4] & 0x0F) << 8) | buf[5];
  // Coordinate sanity: legit taps land in 0-239
  if (x > 239 || y > 239) return false;
  return true;
}

// Tap zones (raw panel coords — independent of display rotation):
//   TOP half    (y < 120) → toggle snooze: start a snoozeDurSec countdown,
//                           or cancel it if already snoozing
//   BOTTOM half (y ≥ 120) → toggle ARMED / DISARMED (the original behavior)
// If the zones feel flipped for how your unit is mounted, swap the
// comparison below (ty < 120 → ty >= 120).
//
// Swipes: a horizontal drag of SWIPE_MIN_PX or more on ANY screen moves
// between radar / clock / weather.  A touch is only classified once the
// finger lifts (no INT activity for TOUCH_END_MS), so a swipe that starts
// on the radar never also fires a tap action.  Taps only act on the radar.
#define TOUCH_END_MS 150

void handleTouch(unsigned long now) {
  static unsigned long lastPoll  = 0;
  static unsigned long lastTap   = 0;
  static bool          touching  = false;
  static unsigned long lastSeen  = 0;
  static uint16_t      startX = 0, startY = 0, lastX = 0, lastY = 0;
  static uint8_t       sessGest  = 0;   // swipe gesture the chip reported this touch

  if (now - lastPoll < 16) return;
  lastPoll = now;

  uint16_t tx = 0, ty = 0;
  uint8_t  gest = 0;
  bool down = readCST816S(tx, ty, gest);   // INT-pin gated → no ghost reads

  if (down && !touching) {
    touching = true;
    sessGest = 0;
    startX = tx; startY = ty;
    lastPresenceMs = now;            // any touch wakes the display / undims
  }
  if (touching && (gest == GEST_SWIPE_LEFT || gest == GEST_SWIPE_RIGHT)) sessGest = gest;

  if (down) {
    lastX = tx; lastY = ty;
    lastSeen = now;
    return;
  }
  if (!touching || (now - lastSeen) < TOUCH_END_MS) return;

  // ── Touch ended — swipe or tap? ──
  touching = false;
  int dx = (int)lastX - (int)startX;
  int dy = (int)lastY - (int)startY;
  int8_t swipe = 0;
  if (abs(dx) >= SWIPE_MIN_PX && abs(dx) > abs(dy)) {
    swipe = dx > 0 ? 1 : -1;
  } else if (sessGest == GEST_SWIPE_RIGHT) {
    swipe = 1;                       // too few samples to see the travel —
  } else if (sessGest == GEST_SWIPE_LEFT) {
    swipe = -1;                      // fall back to the chip's gesture engine
  }
  if (swipe != 0) {
    Serial.printf("[touch] swipe %s  dx=%d\n", swipe > 0 ? "right" : "left", dx);
    lastTap = now;                   // don't let a trailing bounce read as a tap
    changeScreen(swipe);
    return;
  }
  if (abs(dx) >= 15 || abs(dy) >= 15) return;  // vertical/short drag — ignore
  if (curScreen != SCR_RADAR || (now - lastTap) <= 300) return;
  tx = startX; ty = startY;
  {
    lastTap = now;
    hintUntilMs    = now + 1200;     // flash the zone labels so taps are discoverable

    if (ty < 120) {
      // ── Top half: snooze toggle ──
      if (snoozeRemainSec() > 0) {
        snoozeUntil = 0;
        Serial.printf("[touch] tap @%d,%d  → snooze cancelled\n", tx, ty);
        Serial.println("OK:SNOOZE=0");
      } else {
        snoozeUntil = now + (unsigned long)snoozeDurSec * 1000UL;
        Serial.printf("[touch] tap @%d,%d  → snoozed %us\n", tx, ty, snoozeDurSec);
        Serial.println("OK:SNOOZE=" + String(snoozeDurSec));
      }
    } else {
      // ── Bottom half: arm/disarm toggle ──
      enabled = !enabled;
      EEPROM.put(ADDR_ENABLED, (uint8_t)(enabled ? 1 : 0));
      EEPROM.commit();
      Serial.printf("[touch] tap @%d,%d  → %s\n",
                    tx, ty, enabled ? "ENABLED" : "DISABLED");
      Serial.println(enabled ? "OK:ENABLED" : "OK:DISABLED");
    }
    drawDisplay();
  }
}

void loadSettings() {
  uint16_t u16; uint8_t u8;
  EEPROM.get(ADDR_COOL,     u16); if (u16 != 0xFFFF && u16 >= 1   && u16 <= 300)  cooldownSec  = u16;
  EEPROM.get(ADDR_LOCKDLY,  u16); if (u16 != 0xFFFF && u16 >= 5   && u16 <= 120)  lockDelaySec = u16;
  EEPROM.get(ADDR_MAXRANGE, u16); if (u16 != 0xFFFF && u16 >= 500 && u16 <= 5000) maxRangeMm   = u16;
  EEPROM.get(ADDR_MAXX,     u16); if (u16 != 0xFFFF && u16 >= 200 && u16 <= 5000) maxXMm       = u16;
  EEPROM.get(ADDR_LOCKEN,   u8);  if (u8  != 0xFF) lockEnabled = (bool)u8;
  EEPROM.get(ADDR_ENABLED,  u8);  if (u8  != 0xFF) enabled     = (bool)u8;
  EEPROM.get(ADDR_SNOOZEDUR,u16); if (u16 != 0xFFFF && u16 >= 10 && u16 <= 3600) snoozeDurSec = u16;
  EEPROM.get(ADDR_FONT,     u8);  if (u8  != 0xFF && u8 < UI_FONT_COUNT) uiFontIdx = u8;
  EEPROM.get(ADDR_FONTSCALE,u8);  if (u8  != 0xFF && u8 >= 50 && u8 <= 200) fontScalePct = u8;
}

// ── Weather icon drawing — simple 24×24 vector icons ─────────
// Colours for icon parts
#define C_SUN     0xFFE0   // yellow
#define C_CLOUD   0x8410   // grey
#define C_RAIN    0x04BF   // blue
#define C_SNOW    0xFFFF   // white
#define C_BOLT    0xFFE0   // yellow
#define C_MOON    0xC618   // light grey
#define C_FOG     0xBDF7   // pale grey

// Icons are designed on a ~24 px grid and take a scale `s` (1 = the
// small header icon, ~4 = the full-screen weather page).  `bg` is the
// colour behind the icon — the moon's crescent "bite" is painted with it.
#define IS(v) ((int)lroundf((v) * s))

static void iconLine(LovyanGFX *g, int x0, int y0, int x1, int y1, float s, uint16_t col) {
  if (s < 1.5f) g->drawLine(x0, y0, x1, y1, col);
  else          g->drawWideLine(x0, y0, x1, y1, s * 0.55f, col);
}

static void iconSun(LovyanGFX *g, int cx, int cy, float s) {
  g->fillCircle(cx, cy, IS(5), C_SUN);
  for (int i = 0; i < 8; i++) {
    float a = i * 3.14159f / 4.0f;
    iconLine(g, cx + IS(8 * cosf(a)),  cy + IS(8 * sinf(a)),
                cx + IS(11 * cosf(a)), cy + IS(11 * sinf(a)), s, C_SUN);
  }
}

static void iconCloud(LovyanGFX *g, int cx, int cy, uint16_t col, float s) {
  // 3 overlapping fillCircles forming a cloud, plus base rect
  g->fillCircle(cx - IS(5), cy + IS(2), IS(5), col);
  g->fillCircle(cx + IS(5), cy + IS(2), IS(5), col);
  g->fillCircle(cx,         cy - IS(2), IS(6), col);
  g->fillRect(cx - IS(9), cy + IS(2), IS(18), IS(5), col);
}

static void iconMoon(LovyanGFX *g, int cx, int cy, float s, uint16_t bg) {
  g->fillCircle(cx, cy, IS(8), C_MOON);
  g->fillCircle(cx + IS(4), cy - IS(2), IS(7), bg);  // bite to make crescent
}

static void drawWeatherIcon(LovyanGFX *g, int cx, int cy, uint8_t code,
                            float s, uint16_t bg) {
  switch (code) {
    case 0: iconSun(g, cx, cy, s); break;
    case 1: // partly cloudy: small sun + cloud
      iconSun(g, cx - IS(4), cy - IS(4), s);
      iconCloud(g, cx + IS(3), cy + IS(3), C_CLOUD, s);
      break;
    case 2: iconCloud(g, cx, cy, C_CLOUD, s); break;
    case 3: // rain
      iconCloud(g, cx, cy - IS(2), C_CLOUD, s);
      for (int i = 0; i < 3; i++)
        iconLine(g, cx + IS(-6 + i * 6), cy + IS(6), cx + IS(-8 + i * 6), cy + IS(11), s, C_RAIN);
      break;
    case 4: // snow
      iconCloud(g, cx, cy - IS(2), C_CLOUD, s);
      for (int i = 0; i < 3; i++)
        g->fillCircle(cx + IS(-6 + i * 6), cy + IS(9), max(1, IS(1.2f)), C_SNOW);
      break;
    case 5: // thunder
      iconCloud(g, cx, cy - IS(2), C_CLOUD, s);
      g->fillTriangle(cx - IS(1), cy + IS(5), cx + IS(3), cy + IS(5), cx - IS(2), cy + IS(10), C_BOLT);
      g->fillTriangle(cx - IS(2), cy + IS(10), cx + IS(4), cy + IS(10), cx + IS(1), cy + IS(13), C_BOLT);
      break;
    case 6: // fog
      for (int i = 0; i < 4; i++)
        g->fillRect(cx + IS(-9 + (i & 1) * 2), cy + IS(-6 + i * 4), IS(16), max(1, IS(1.4f)), C_FOG);
      break;
    case 7: iconMoon(g, cx, cy, s, bg); break;
    case 8: // cloudy night
      iconMoon(g, cx - IS(4), cy - IS(4), s, bg);
      iconCloud(g, cx + IS(3), cy + IS(3), C_CLOUD, s);
      break;
  }
}
#undef IS

// ── Radar drawing (full-frame to sprite, then push) ──────────
void mmToPx(int16_t xMm, int16_t yMm, int16_t &px, int16_t &py) {
  px = (int16_t)(RADAR_CX + ((int32_t)xMm * RADAR_R) / (int32_t)maxRangeMm);
  py = (int16_t)(RADAR_SY - ((int32_t)yMm * RADAR_R) / (int32_t)maxRangeMm);
}

// Draw a string centred at (x,y) in the selected UI font, then restore
// the default 6×8 font + datum so setCursor/print micro-labels still work.
void uiText(LovyanGFX *g, const char *s, int x, int y, uint16_t col) {
  g->setFont(UI_FONTS[uiFontIdx]);
  g->setTextSize(uiScale());
  g->setTextColor(col);
  g->setTextDatum(textdatum_t::middle_center);
  g->drawString(s, x, y);
  g->setFont(&fonts::Font0);
  g->setTextSize(1);
  g->setTextDatum(textdatum_t::top_left);
}

// Weather temp ("72°F") in the UI font with a drawn degree ring, right
// edge ending near `rightX`, vertical middle at `cy`.
void uiWeatherTemp(LovyanGFX *g, int rightX, int cy) {
  g->setFont(UI_FONTS[uiFontIdx]);
  g->setTextSize(uiScale());
  g->setTextColor(C_TEXT);
  g->setTextDatum(textdatum_t::middle_left);
  char ub[2] = { weatherUnit, 0 };
  int numW  = g->textWidth(weatherTempStr);
  int unitW = g->textWidth(ub);
  int sx    = rightX - (numW + 8 + unitW);
  g->drawString(weatherTempStr, sx, cy);
  g->drawCircle(sx + numW + 4, cy - (g->fontHeight() / 3), 2, C_TEXT);
  g->drawString(ub, sx + numW + 8, cy);
  g->setFont(&fonts::Font0);
  g->setTextSize(1);
  g->setTextDatum(textdatum_t::top_left);
}

void drawRadar(LovyanGFX *g) {
  g->fillScreen(C_BG);

  // Four themes — green (disarmed), amber (snoozed), red (threat),
  // blue (armed + clear).
  uint16_t snoozeLeft = snoozeRemainSec();
  uint16_t arcCol, lineCol, sensorCol, dotCol;
  if (!enabled) {
    arcCol = C_GREEN_ARC; lineCol = C_GREEN_LINE;
    sensorCol = C_GREEN_SENSOR; dotCol = C_GREEN_DOT;
  } else if (snoozeLeft > 0) {
    arcCol = C_AMB_ARC; lineCol = C_AMB_LINE;
    sensorCol = C_AMB_SENSOR; dotCol = C_AMB_DOT;
  } else if (activeCount >= 2) {
    arcCol = C_RED_ARC; lineCol = C_RED_LINE;
    sensorCol = C_RED_SENSOR; dotCol = C_RED_DOT;
  } else {
    arcCol = C_BLUE_ARC; lineCol = C_BLUE_LINE;
    sensorCol = C_BLUE_SENSOR; dotCol = C_TARGET_DOT;
  }

  // Threat pulse — for the first 2 s of a threat, strobe the arcs
  // between full and dimmed red so the state change grabs attention.
  unsigned long nowMs = millis();
  if (threatSinceMs != 0 && (nowMs - threatSinceMs) < THREAT_PULSE_MS) {
    if ((nowMs / 250) % 2) {
      arcCol  = dimColor(arcCol, 1, 3);
      lineCol = dimColor(lineCol, 1, 3);
    }
  }

  // Range arcs centred at the bottom — only the upper half is visible
  // on the round 240×240 panel, naturally creating a half-circle radar.
  for (int i = 1; i <= RADAR_ARCS; i++) {
    int16_t r = (int16_t)((uint32_t)RADAR_R * i / RADAR_ARCS);
    g->drawCircle(RADAR_CX, RADAR_SY, r, arcCol);
  }
  g->fillRect(0, RADAR_SY + 1, SCREEN_W, SCREEN_H - RADAR_SY - 1, C_BG);
  g->drawFastVLine(RADAR_CX, 0, RADAR_SY, lineCol);

  // Ripple — concentric half-circles expanding outward from the sensor
  // like a sonar ping, fading smoothly as they grow.  Each ring grows
  // from r=0 (no pop-in) and is skipped only once it's already nearly
  // invisible near the edge (no pop-out) — this kills the flicker the
  // old hard r<6 cutoff + clamped-minimum brightness caused.
  for (int rp = 0; rp < RIPPLE_COUNT; rp++) {
    unsigned long t = (nowMs + (unsigned long)rp * RIPPLE_PERIOD_MS / RIPPLE_COUNT)
                      % RIPPLE_PERIOD_MS;
    float   phase  = (float)t / RIPPLE_PERIOD_MS;    // 0..1 expand
    float   bright = 1.0f - phase;                   // 1 at sensor → 0 at edge
    if (bright <= 0.10f) continue;                   // already invisible — skip cleanly
    uint8_t num = (uint8_t)(bright * 6.0f);          // 6-step fade
    if (num < 1) continue;
    int16_t r = (int16_t)(phase * RADAR_R);
    // Skip when the ripple lands on a permanent range arc — overdrawing
    // the static ring is what makes it blink as the ripple passes through.
    bool onArc = false;
    for (int i = 1; i <= RADAR_ARCS; i++) {
      int16_t pr = (int16_t)((uint32_t)RADAR_R * i / RADAR_ARCS);
      if (abs(r - pr) < 5) { onArc = true; break; }
    }
    if (onArc) continue;
    g->drawCircle(RADAR_CX, RADAR_SY, r, dimColor(arcCol, num, 6));
  }
  // Re-clear below the sensor — ripple circles dip under it.
  g->fillRect(0, RADAR_SY + 1, SCREEN_W, SCREEN_H - RADAR_SY - 1, C_BG);

  // Distance labels along the centre line (in meters).  The outermost
  // arc is skipped — its label would collide with the header text.
  g->setTextSize(1);
  g->setTextColor(dimColor(C_TEXT, 2, 3));
  for (int i = 1; i < RADAR_ARCS; i++) {
    int16_t r = (int16_t)((uint32_t)RADAR_R * i / RADAR_ARCS);
    float meters = (float)maxRangeMm * i / RADAR_ARCS / 1000.0f;
    char lbl[8];
    snprintf(lbl, sizeof(lbl), "%.1fm", meters);
    g->setCursor(RADAR_CX + 4, RADAR_SY - r + 2);
    g->print(lbl);
  }

  g->fillCircle(RADAR_CX, RADAR_SY, 4, sensorCol);

  // "Targets: N" near the top, then ARMED/DISARMED line below in the
  // current theme colour (so the label and the radar reinforce each other).
  char buf[24];
  snprintf(buf, sizeof(buf), "Targets: %d", activeCount);
  uiText(g, buf, RADAR_CX, 28, C_TEXT);

  // Mode label — SNOOZE shows a live countdown so a glance tells you
  // how long until protection resumes.
  char modeBuf[20];
  if (!enabled) {
    snprintf(modeBuf, sizeof(modeBuf), "DISARMED");
  } else if (snoozeLeft > 0) {
    snprintf(modeBuf, sizeof(modeBuf), "SNOOZE %u:%02u", snoozeLeft / 60, snoozeLeft % 60);
  } else {
    snprintf(modeBuf, sizeof(modeBuf), "ARMED");
  }
  uiText(g, modeBuf, RADAR_CX, 52, arcCol);

  // Weather widget — icon on the left, temperature on the right.
  // Only drawn once the Electron app pushes a `SET WEATHER` command.
  // The degree symbol is drawn as a small circle (the font has no °).
  if (weatherSet) {
    drawWeatherIcon(g, 30, 82, weatherCode, 1.0f, C_BG);
    uiWeatherTemp(g, 222, 82);
  }

  // Target dots — fading trail first (oldest dimmest/smallest), then
  // the live dot on top.  The trail makes direction of travel readable.
  for (int i = 0; i < 3; i++) {
    if (!targets[i].valid) continue;
    for (int k = 0; k < (int)trailN[i] - 1; k++) {
      int16_t tpx, tpy;
      mmToPx((int16_t)trailX[i][k], (int16_t)trailY[i][k], tpx, tpy);
      tpx = constrain(tpx, DOT_R, SCREEN_W - 1 - DOT_R);
      tpy = constrain(tpy, DOT_R, RADAR_SY - DOT_R - 1);
      uint8_t age = trailN[i] - 1 - k;             // 1 = newest trail point
      g->fillCircle(tpx, tpy, max(2, DOT_R - 1 - age),
                    dimColor(dotCol, 1, 1 + age));
    }
    int16_t px, py;
    mmToPx((int16_t)smoothX[i], (int16_t)smoothY[i], px, py);
    px = constrain(px, DOT_R, SCREEN_W - 1 - DOT_R);
    py = constrain(py, DOT_R, RADAR_SY - DOT_R - 1);
    g->fillCircle(px, py, DOT_R, dotCol);
  }

  // Tap-zone hints — shown briefly on boot and after any tap so the
  // invisible zones are discoverable.
  if ((long)(hintUntilMs - millis()) > 0) {
    uint16_t hintCol = dimColor(C_TEXT, 3, 4);
    g->drawFastHLine(40, 120, 160, dimColor(C_TEXT, 1, 3));  // zone divider
    g->setTextSize(1);
    g->setTextColor(hintCol);
    const char *topHint = "TAP: SNOOZE";
    g->setCursor(RADAR_CX - (int)strlen(topHint) * 3, 104);
    g->print(topHint);
    const char *botHint = "TAP: ARM/DISARM";
    g->setCursor(RADAR_CX - (int)strlen(botHint) * 3, 130);
    g->print(botHint);
    const char *swipeHint = "< SWIPE: WEATHER / CLOCK >";
    g->setCursor(RADAR_CX - (int)strlen(swipeHint) * 3, 146);
    g->print(swipeHint);
  }
}

// ── Boot splash — Argus "radar eye" emblem ───────────────────
// All vector primitives; cyan armed-theme.  `progress` 0..1 fills the
// bottom bar over the splash duration.  Animated via millis() so the
// ripple/dots move while it's shown.
void drawSplash(float progress) {
  LovyanGFX *g = fb.getBuffer() ? (LovyanGFX *)&fb : (LovyanGFX *)&tft;
  g->fillScreen(C_BG);
  const int cx = 120, cy = 86;
  unsigned long now = millis();

  // Sonar ripple pulsing outward from the eye
  for (int rp = 0; rp < 2; rp++) {
    float ph = fmodf(now / 1400.0f + rp * 0.5f, 1.0f);
    int   r  = 18 + (int)(ph * 30);
    uint8_t num = (uint8_t)max(1.0f, (1.0f - ph) * 5.0f);
    g->drawCircle(cx, cy, r, dimColor(C_BLUE_ARC, num, 5));
  }

  // Concentric radar rings
  g->drawCircle(cx, cy, 46, dimColor(C_BLUE_ARC, 3, 5));
  g->drawCircle(cx, cy, 38, dimColor(C_BLUE_ARC, 2, 5));

  // Radar tick marks at N / E / S / W
  for (int a = 0; a < 360; a += 90) {
    float rad = a * 3.14159f / 180.0f;
    g->drawLine(cx + cosf(rad) * 48, cy + sinf(rad) * 48,
                cx + cosf(rad) * 55, cy + sinf(rad) * 55,
                dimColor(C_BLUE_ARC, 3, 5));
  }

  // The eye — almond outline, iris, pupil, glint
  g->drawEllipse(cx, cy, 30, 18, C_BLUE_SENSOR);
  g->drawEllipse(cx, cy, 29, 17, C_BLUE_SENSOR);
  g->fillCircle(cx, cy, 12, C_BLUE_SENSOR);   // iris
  g->fillCircle(cx, cy, 6,  C_BG);            // pupil
  g->fillCircle(cx - 3, cy - 4, 2, C_TEXT);   // glint

  // Wordmark — Orbitron for brand identity (independent of UI font)
  g->setFont(&fonts::Orbitron_Light_24);
  g->setTextSize(0.6f);
  g->setTextColor(C_TEXT);
  g->setTextDatum(textdatum_t::middle_center);
  g->drawString("PROJECT ARGUS", cx, 150);

  // "booting" with animated dots
  int nd = (now / 400) % 4;
  char bt[16] = "booting";
  for (int i = 0; i < nd; i++) strcat(bt, ".");
  g->setFont(&fonts::FreeSans9pt7b);
  g->setTextSize(1);
  g->setTextColor(dimColor(C_TEXT, 2, 3));
  g->drawString(bt, cx, 176);

  // Progress bar
  const int bw = 130, bx = cx - bw / 2, by = 204;
  g->drawRoundRect(bx, by, bw, 6, 3, dimColor(C_TEXT, 1, 3));
  int fillW = (int)(bw * (progress < 0 ? 0 : progress > 1 ? 1 : progress));
  if (fillW > 0) g->fillRoundRect(bx, by, fillW, 6, 3, C_BLUE_SENSOR);

  // Restore defaults for the rest of the UI
  g->setFont(&fonts::Font0);
  g->setTextSize(1);
  g->setTextDatum(textdatum_t::top_left);

  if (fb.getBuffer()) fb.pushSprite(0, 0);
}

// ── Full-screen digital clock ────────────────────────────────
// Its own swipe screen, and also the idle face the radar falls back to
// after IDLE_CLOCK_MS with nobody around.  Big 7-segment digits with
// faint "unlit" segments behind them like a real LCD, a blinking colon,
// and a ring of minute ticks that fills as the hour goes by.
#define CLK_COL     C_BLUE_SENSOR      // lit segments
#define SEG_W       36                 // digit cell width
#define SEG_H       76                 // digit cell height
#define SEG_T       8                  // segment thickness
#define SEG_GAP     2                  // gap between neighbouring segments
#define SEG_SPACE   7                  // space between digits
#define COLON_SPACE 20                 // width given to the colon

// Segment bits: a=top b=upper-right c=lower-right d=bottom e=lower-left
// f=upper-left g=middle
static const uint8_t SEG_MASK[10] = {
  0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F
};

// One 7-segment digit with its top-left at (x,y).  digit < 0 draws only
// the unlit ghost segments.
static void drawSegDigit(LovyanGFX *g, int x, int y, int digit,
                         uint16_t on, uint16_t off) {
  const int T = SEG_T, W = SEG_W, H = SEG_H, G = SEG_GAP, R = SEG_T / 2;
  const int mid  = y + H / 2;
  const int hLen = W - T - 2 * G;                    // horizontal bar length
  const int vTop = (mid - T / 2) - (y + T / 2) - 2 * G;   // vertical bar length
  uint8_t m = digit >= 0 ? SEG_MASK[digit % 10] : 0;
  struct { int x, y, w, h; } seg[7] = {
    { x + T / 2 + G, y,              hLen, T },      // a
    { x + W - T,     y + T / 2 + G,  T, vTop },      // b
    { x + W - T,     mid + G,        T, vTop },      // c
    { x + T / 2 + G, y + H - T,      hLen, T },      // d
    { x,             mid + G,        T, vTop },      // e
    { x,             y + T / 2 + G,  T, vTop },      // f
    { x + T / 2 + G, mid - T / 2,    hLen, T },      // g
  };
  for (int i = 0; i < 7; i++)
    g->fillRoundRect(seg[i].x, seg[i].y, seg[i].w, seg[i].h, R,
                     (m & (1 << i)) ? on : off);
}

// Status line (ARMED / SNOOZE m:ss / DISARMED) in the theme colour —
// shared by the clock and weather screens.
static void drawModeLine(LovyanGFX *g, int y) {
  uint16_t snoozeLeft = snoozeRemainSec();
  char modeBuf[20];
  uint16_t modeCol;
  if (!enabled)            { snprintf(modeBuf, sizeof(modeBuf), "DISARMED"); modeCol = C_GREEN_ARC; }
  else if (snoozeLeft > 0) { snprintf(modeBuf, sizeof(modeBuf), "SNOOZE %u:%02u", snoozeLeft / 60, snoozeLeft % 60); modeCol = C_AMB_ARC; }
  else if (activeCount >= 2) { snprintf(modeBuf, sizeof(modeBuf), "THREAT"); modeCol = C_RED_ARC; }
  else                     { snprintf(modeBuf, sizeof(modeBuf), "ARMED"); modeCol = C_BLUE_ARC; }
  uiText(g, modeBuf, RADAR_CX, y, modeCol);
}

// uiText, shrunk if needed so it fits within maxW pixels.
static void uiTextFit(LovyanGFX *g, const char *s, int x, int y, uint16_t col, int maxW) {
  g->setFont(UI_FONTS[uiFontIdx]);
  float sc = uiScale();
  g->setTextSize(sc);
  int w = g->textWidth(s);
  if (w > maxW) sc = sc * maxW / w;
  g->setTextSize(sc);
  g->setTextColor(col);
  g->setTextDatum(textdatum_t::middle_center);
  g->drawString(s, x, y);
  g->setFont(&fonts::Font0);
  g->setTextSize(1);
  g->setTextDatum(textdatum_t::top_left);
}

void drawClock(LovyanGFX *g) {
  g->fillScreen(C_BG);
  bool synced = clkH >= 0;
  int h = 0, m = 0;
  if (synced) currentTime(h, m);
  bool pm  = h >= 12;
  int  h12 = h % 12; if (h12 == 0) h12 = 12;

  // If the app hasn't synced the clock in >2 h the time is drifting on
  // millis() alone — gray it out so a stale reading isn't trusted.
  bool stale = synced && (millis() - clkSyncMs) > CLK_STALE_MS;
  uint16_t onCol  = stale ? dimColor(C_TEXT, 1, 2) : CLK_COL;
  uint16_t offCol = dimColor(onCol, 1, 9);

  // Minute ring — 60 ticks, lit up to the current minute
  for (int i = 0; i < 60; i++) {
    float a  = (i * 6 - 90) * 3.14159f / 180.0f;
    int   r0 = (i % 5 == 0) ? 102 : 105;
    uint16_t c = (synced && i <= m) ? dimColor(onCol, 2, 3) : dimColor(C_TEXT, 1, 6);
    g->drawLine(RADAR_CX + (int)(r0 * cosf(a)),  120 + (int)(r0 * sinf(a)),
                RADAR_CX + (int)(110 * cosf(a)), 120 + (int)(110 * sinf(a)), c);
  }

  // Digits — hour without a leading zero, centred as a group
  int  digits[4] = { h12 / 10, h12 % 10, m / 10, m % 10 };
  bool showFirst = !synced || h12 >= 10;
  int  totalW = (showFirst ? 4 : 3) * SEG_W + (showFirst ? 2 : 1) * SEG_SPACE + COLON_SPACE;
  int  x = RADAR_CX - totalW / 2;
  const int y = 74;
  for (int i = 0; i < 4; i++) {
    if (i == 0 && !showFirst) continue;
    drawSegDigit(g, x, y, synced ? digits[i] : -1, onCol, offCol);
    x += SEG_W;
    if (i == 1) {
      // Colon — blinks once a second while the clock is live
      bool lit = synced && !stale && ((millis() / 500) % 2 == 0);
      uint16_t cc = lit ? onCol : offCol;
      int cx = x + COLON_SPACE / 2;
      g->fillCircle(cx, y + SEG_H / 3,     SEG_T / 2 + 1, cc);
      g->fillCircle(cx, y + SEG_H * 2 / 3, SEG_T / 2 + 1, cc);
      x += COLON_SPACE;
    } else if (i < 3) {
      x += SEG_SPACE;
    }
  }

  drawModeLine(g, 44);

  if (!synced) {
    uiTextFit(g, "Waiting for app", RADAR_CX, 178, dimColor(C_TEXT, 2, 3), 150);
    return;
  }

  // "PM · Fri Dec 4" under the digits
  char line[24];
  if (clkMo >= 1) {
    static const char *DOW[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    static const char *MON[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                "Jul","Aug","Sep","Oct","Nov","Dec"};
    snprintf(line, sizeof(line), "%s  %s %s %d", pm ? "PM" : "AM",
             DOW[clkDow % 7], MON[(clkMo - 1) % 12], clkDay);
  } else {
    snprintf(line, sizeof(line), "%s", pm ? "PM" : "AM");
  }
  uiTextFit(g, line, RADAR_CX, 178, dimColor(C_TEXT, 3, 4), 160);
}

// ── Full-screen weather ──────────────────────────────────────
static const char *weatherName(uint8_t code) {
  static const char *N[] = { "Sunny", "Partly Cloudy", "Cloudy", "Rain", "Snow",
                             "Thunderstorms", "Fog", "Clear", "Partly Cloudy" };
  return code <= 8 ? N[code] : "";
}

// Sky tint per condition (top of screen; fades to black at the bottom)
static void weatherSky(uint8_t code, uint8_t &r, uint8_t &gg, uint8_t &b) {
  static const uint8_t SKY[9][3] = {
    { 96, 56,  0 },   // sunny — warm amber
    { 36, 52, 88 },   // partly cloudy
    { 44, 50, 62 },   // cloudy
    { 10, 32, 74 },   // rain
    { 60, 72, 96 },   // snow
    { 44, 20, 76 },   // thunder
    { 52, 52, 52 },   // fog
    {  6, 12, 56 },   // clear night
    { 22, 28, 56 },   // cloudy night
  };
  const uint8_t *c = SKY[code <= 8 ? code : 2];
  r = c[0]; gg = c[1]; b = c[2];
}

void drawWeather(LovyanGFX *g) {
  // Vertical gradient background
  uint8_t sr, sg, sb;
  weatherSky(weatherSet ? weatherCode : 2, sr, sg, sb);
  if (!weatherSet) { sr /= 3; sg /= 3; sb /= 3; }
  auto skyAt = [&](int y) -> uint16_t {
    int k = 240 - y;                                  // 240 at top → 0 at bottom
    return g->color565(sr * k / 240, sg * k / 240, sb * k / 240);
  };
  for (int y = 0; y < SCREEN_H; y++) g->drawFastHLine(0, y, SCREEN_W, skyAt(y));

  // Small time + date at the top when the clock is synced
  if (clkH >= 0) {
    int h, m; currentTime(h, m);
    int h12 = h % 12; if (h12 == 0) h12 = 12;
    char tbuf[12];
    snprintf(tbuf, sizeof(tbuf), "%d:%02d %s", h12, m, h >= 12 ? "PM" : "AM");
    uiTextFit(g, tbuf, RADAR_CX, 36, dimColor(C_TEXT, 3, 4), 120);
  }

  if (!weatherSet) {
    drawWeatherIcon(g, RADAR_CX, 100, 2, 3.2f, skyAt(100));
    uiTextFit(g, "No weather yet", RADAR_CX, 168, C_TEXT, 170);
    uiTextFit(g, "Waiting for app", RADAR_CX, 196, dimColor(C_TEXT, 2, 3), 150);
    return;
  }

  const int iconY = 94;
  drawWeatherIcon(g, RADAR_CX, iconY, weatherCode, 3.6f, skyAt(iconY));

  // Big temperature — number, drawn degree ring, unit
  g->setFont(&fonts::FreeSansBold24pt7b);
  g->setTextSize(1.2f);
  g->setTextColor(0xFFFF);
  g->setTextDatum(textdatum_t::middle_left);
  char ub[2] = { weatherUnit, 0 };
  int numW  = g->textWidth(weatherTempStr);
  int unitW = g->textWidth(ub);
  const int ringGap = 16;
  int sx = RADAR_CX - (numW + ringGap + unitW) / 2;
  const int ty = 164;
  g->drawString(weatherTempStr, sx, ty);
  int rx = sx + numW + ringGap / 2, ry = ty - g->fontHeight() / 3;
  g->fillCircle(rx, ry, 6, 0xFFFF);
  g->fillCircle(rx, ry, 3, skyAt(ry));
  g->drawString(ub, sx + numW + ringGap, ty);
  g->setFont(&fonts::Font0);
  g->setTextSize(1);
  g->setTextDatum(textdatum_t::top_left);

  uiTextFit(g, weatherName(weatherCode), RADAR_CX, 204, dimColor(C_TEXT, 3, 4), 160);
}
