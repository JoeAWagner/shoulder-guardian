// The three screens: radar, clock, weather.  Each draws a full frame into G.
#pragma once

static const RGB TH_GREEN = { 40, 225, 120};        // disarmed
static const RGB TH_AMBER = {255, 160,  30};        // snoozed
static const RGB TH_RED   = {255,  45,  50};        // armed, 2+ people
static const RGB TH_BLUE  = { 40, 150, 255};        // armed, clear or 1 person
static const RGB INK      = {226, 234, 245};
static const RGB INK_DIM  = {140, 156, 178};

static inline int cap8(int px) { return px * 8 * min((int)fontScalePct, 130) / 100; }   // larger would overlap
static inline const lgfx::GFXfont* uiFont() { return UI_FONTS[uiFontIdx]; }
static inline int wave(uint32_t ms, int period) {   // smooth 0..255..0
  return (int)(127.5f - 127.5f * cosf((ms % period) * 6.28318f / period));
}

struct Mode { RGB col; char label[16]; bool threat; };
static Mode currentMode() {
  Mode m; uint16_t sn = snoozeRemainSec();
  m.threat = false;
  if (!enabled)              { m.col = TH_GREEN; strcpy(m.label, "DISARMED"); }
  else if (sn > 0)           { m.col = TH_AMBER; snprintf(m.label, sizeof m.label, "SNOOZE %u:%02u", sn / 60, sn % 60); }
  else if (activeCount >= 2) { m.col = TH_RED;   strcpy(m.label, "THREAT"); m.threat = true; }
  else                       { m.col = TH_BLUE;  strcpy(m.label, "ARMED"); }
  return m;
}

// "● ARMED" centred on x
static void modeTag(const Mode& m, int x, int y, int capPx, int maxW) {
  int w = textWidthPx(uiFont(), m.label, cap8(capPx), 1);
  if (w > maxW) w = maxW;
  int left = x - (w + capPx + 4) / 2, r = max(3, capPx * 3 / 8);
  glow(left + r, y, r * 7, m.col, 150);
  discAA(left + r, y, r, lerpRGB(m.col, WHITE, 90));
  text(uiFont(), m.label, left + capPx + 4, y, cap8(capPx), lerpRGB(m.col, WHITE, 60), 255, AL_LEFT, 1, maxW);
}

static void tempLabel(char* out, size_t n) { snprintf(out, n, "%s", weatherTempStr); }

// Small icon + temperature + drawn degree ring, centred on x
static void weatherChip(int x, int y, int capPx) {
  if (!weatherSet) return;
  char t[8]; tempLabel(t, sizeof t);
  int w = textWidthPx(uiFont(), t, cap8(capPx)), left = x - (24 + 3 + w + 6) / 2;
  icon24(weatherCode, left, y - 12);
  text(uiFont(), t, left + 27, y, cap8(capPx), INK, 255, AL_LEFT);
  int dx = left + 27 + w + 4, dy = y - capPx / 2 + 1;
  ringAdd(dx, dy, 30, spread(INK), 255, false);
}

static void timeLabel(char* out, size_t n, bool ampm) {
  int h, m; currentTime(h, m);
  int h12 = h % 12; if (!h12) h12 = 12;
  snprintf(out, n, ampm ? "%d:%02d %s" : "%d:%02d", h12, m, h >= 12 ? "PM" : "AM");
}

// ── Radar ────────────────────────────────────────────────────
static void drawRadar(uint32_t now) {
  Mode m = currentMode();
  int  beat   = m.threat ? wave(now, now - threatSinceMs < THREAT_PULSE_MS ? 400 : 1100) : 0;
  blitMap(RADAR_MAP, m.col, m.threat ? 175 + beat * 80 / 255 : 255);

  // Sonar ping: soft rings that grow out of the sensor and fade
  uint32_t c = spread(m.col);
  for (int i = 0; i < 2; i++) {
    int ph = (now + i * RIPPLE_PERIOD_MS / 2) % RIPPLE_PERIOD_MS * 1000 / RIPPLE_PERIOD_MS;
    int a  = (1000 - ph) * 170 / 1000, r16 = ph * RADAR_R * 16 / 1000;
    static const uint8_t PROF[6] = { 255, 170, 110, 66, 34, 14 };       // bright edge, soft tail
    for (int k = 0; k < 6; k++) ringAdd(RADAR_CX, RADAR_SY, r16 - k * 20, c, a * PROF[k] >> 8, true);
  }

  // Range labels
  for (int i = 1; i < RADAR_ARCS; i++) {
    char lbl[8];
    int dm = maxRangeMm * i / RADAR_ARCS / 100;
    snprintf(lbl, sizeof lbl, "%d.%dm", dm / 10, dm % 10);
    text(&fonts::FreeSans12pt7b, lbl, RADAR_CX + 5, RADAR_SY - RADAR_R * i / RADAR_ARCS + 9, 7 * 8, INK_DIM, 200, AL_LEFT);
  }

  // Sensor
  glow(RADAR_CX, RADAR_SY, 54, m.col, 200);
  discAA(RADAR_CX, RADAR_SY, 4, lerpRGB(m.col, WHITE, 170));

  // People: eased between radar frames so they glide instead of stepping
  static float ex[3], ey[3]; static bool on[3];
  RGB dot = m.threat ? RGB{255, 80, 60} : RGB{70, 255, 150};
  for (int i = 0; i < 3; i++) {
    if (!targets[i].valid) { on[i] = false; continue; }
    if (!on[i]) { ex[i] = smoothX[i]; ey[i] = smoothY[i]; on[i] = true; }
    ex[i] += (smoothX[i] - ex[i]) * 0.35f; ey[i] += (smoothY[i] - ey[i]) * 0.35f;
    auto place = [](float mx, float my, int& px, int& py) {             // mm -> 1/16 px, kept on the glass
      float x = mx * RADAR_R / maxRangeMm, y = RADAR_SY - 120 - my * RADAR_R / maxRangeMm;
      float d = sqrtf(x * x + y * y);
      if (d > 108) { x *= 108 / d; y *= 108 / d; }
      px = (int)((120 + x) * 16); py = min((int)((120 + y) * 16), (RADAR_SY - 6) * 16);
    };
    int px, py;
    for (int k = 0; k < (int)trailN[i] - 1; k++) {
      place(trailX[i][k], trailY[i][k], px, py);
      glow(px >> 4, py >> 4, 12 + k * 3, dot, 60 + k * 35);
    }
    place(ex[i], ey[i], px, py);
    int pulse = (now + i * 300) % 1600;
    glow(px >> 4, py >> 4, 46, dot, 190);
    ringAdd(px >> 4, py >> 4, (6 + pulse * 12 / 1600) * 16 + (pulse * 192 / 1600 & 15), spread(dot), (1600 - pulse) * 150 / 1600, false);
    disc16(px, py, 6 * 16, dot, 255);
    disc16(px, py, 3 * 16, WHITE, 230);
  }

  // Red light around the rim while there is a threat
  if (m.threat)
    for (int k = 0; k < 14; k++) ringAdd(120, 120, (119 - k) * 16, spread(m.col), (14 - k) * (50 + beat * 3 / 4) / 14, false);

  // Header
  modeTag(m, RADAR_CX, 37, 12, 112);
  char who[16];
  if (activeCount == 0) strcpy(who, "Clear");
  else snprintf(who, sizeof who, activeCount == 1 ? "1 person" : "%d people", activeCount);
  text(uiFont(), who, RADAR_CX, 55, cap8(8), INK, 220, AL_CENTER, 0, 110);

  // Time and weather either side of the sensor
  if (clkH >= 0) { char t[12]; timeLabel(t, sizeof t, false); text(uiFont(), t, 64, 196, cap8(9), INK, 235, AL_CENTER, 0, 52); }
  weatherChip(175, 196, 9);

  // Tap-zone hints, shown on boot and after a tap
  long left = (long)(hintUntilMs - now);
  if (left > 0) {
    int a = left < 300 ? left * 255 / 300 : 255;
    const char* top = snoozeRemainSec() ? "TAP: RESUME" : "TAP: SNOOZE";
    const char* bot = enabled ? "TAP: DISARM" : "TAP: ARM";
    for (int i = 0; i < 2; i++) {
      pill(56, i ? 130 : 88, 128, 24, {10, 16, 26}, a * 215 >> 8);
      text(uiFont(), i ? bot : top, 120, i ? 142 : 100, cap8(8), INK, a, AL_CENTER, 1, 108);
    }
  }
}

// ── Clock ────────────────────────────────────────────────────
static void drawClock(uint32_t now) {
  Mode m = currentMode();
  bool synced = clkH >= 0, stale = synced && now - clkSyncMs > CLK_STALE_MS;
  int  h = 0, mi = 0;
  if (synced) currentTime(h, mi);
  RGB tint = stale ? INK_DIM : m.col;               // grey once the time can no longer be trusted
  blitMap(CLOCK_MAP, tint, 255);

  // Minute ring: filled up to now, with a light on the current minute
  uint32_t dim = spread(RGB{46, 54, 68});
  for (int i = 0; i < 60; i++) {
    bool lit = synced && i <= mi;
    uint32_t c = lit ? spread(lerpRGB(scaleRGB(tint, 120), lerpRGB(tint, WHITE, 80), i * 255 / max(mi, 1))) : dim;
    for (int k = TICK_START[i]; k < TICK_START[i + 1]; k++) mixPx(TICK_POS[k] % 240, TICK_POS[k] / 240, c, TICK_A[k]);
  }
  if (synced && !stale) {
    float a = (mi * 6 - 90) * 0.0174533f;
    glow(120 + (int)lroundf(109 * cosf(a)), 120 + (int)lroundf(109 * sinf(a)), 34, tint, 120 + wave(now, 2000) / 3);
  }

  static const char SET[] = "0123456789:";
  char t[8] = "--:--";
  if (synced) timeLabel(t, sizeof t, false);
  if (!synced) {
    modeTag(m, 120, 62, 10, 110);
    text(uiFont(), "Waiting for app", 120, 120, cap8(11), INK, 220, AL_CENTER, 0, 160);
    return;
  }
  const int top = 82;
  int x = 120 - numWidth(NUM_CLOCK, SET, t) / 2;
  for (const char* p = t; *p; p++) {
    int a = (*p == ':' && !stale) ? 90 + wave(now, 2000) * 165 / 255 : 255;
    x += numChar(NUM_CLOCK[numIndex(SET, *p)], NUM_CLOCK_PX, x, top, NUM_CLOCK_H,
                 stale ? INK_DIM : WHITE, stale ? INK_DIM : lerpRGB(tint, WHITE, 110), a);
  }

  char line[24] = "";
  static const char* DOW[] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};
  static const char* MON[] = {"JAN","FEB","MAR","APR","MAY","JUN","JUL","AUG","SEP","OCT","NOV","DEC"};
  if (clkMo >= 1) snprintf(line, sizeof line, "%s %s %d", DOW[clkDow % 7], MON[(clkMo - 1) % 12], clkDay);
  text(uiFont(), line, 120, 60, cap8(9), INK, 225, AL_CENTER, 1, 130);

  const char* ap = h >= 12 ? "PM" : "AM";
  text(uiFont(), ap, weatherSet ? 84 : 120, 166, cap8(9), INK_DIM, 255, AL_CENTER, 1);
  weatherChip(138, 166, 9);
  modeTag(m, 120, 189, 8, 90);
}

// ── Weather ──────────────────────────────────────────────────
static const char* weatherName(uint8_t code) {
  static const char* N[] = { "Sunny", "Partly Cloudy", "Cloudy", "Rain", "Snow",
                             "Thunderstorms", "Fog", "Clear", "Partly Cloudy" };
  return code <= 8 ? N[code] : "";
}
static inline uint32_t hash32(uint32_t v) { v = (v ^ 61) ^ (v >> 16); v *= 9; v ^= v >> 4; v *= 0x27d4eb2d; return v ^ (v >> 15); }

static void weatherFx(uint32_t now) {
  if (weatherCode == 3 || weatherCode == 5) {       // rain
    uint32_t c = spread(RGB{150, 205, 255});
    for (int i = 0; i < 30; i++) {
      uint32_t r = hash32(i + 1);
      int span = 130, y = ((now * (16 + (r & 7)) / 100) + (r >> 8) % span) % span;
      int x16 = ((r >> 16) % 220 + 14) * 16 - y * 4, a = min(y * 6, min(130, (span - y) * 5)) * (2 + (r >> 4 & 1)) / 3;
      for (int k = 0; k < 10; k++) {
        int xx = x16 - k * 4, f = xx & 15, aa = a * (k + 2) / 12;
        addPx(xx >> 4, 104 + y + k, c, aa * (16 - f) >> 4); addPx((xx >> 4) + 1, 104 + y + k, c, aa * f >> 4);
      }
    }
  } else if (weatherCode == 4) {                    // snow
    for (int i = 0; i < 26; i++) {
      uint32_t r = hash32(i + 77);
      int span = 135 * 16, y = ((now * (3 + (r & 3)) / 13) + (r >> 8) % span) % span;
      int x = ((r >> 16) % 216 + 12) * 16 + (int)(80 * sinf(now / 900.0f + i));
      disc16(x, 102 * 16 + y, 16 + (r >> 5 & 15), WHITE, min(200, min(y / 2, (span - y) / 2)));
    }
  } else if (weatherCode == 7 || weatherCode == 8) { // twinkling stars
    static const uint8_t P[][2] = { {32,92}, {205,104}, {52,128}, {190,62}, {24,118}, {214,132}, {70,36}, {172,26} };
    for (int i = 0; i < 8; i++) {
      int a = wave(now + i * 731, 2300 + i * 310);
      glow(P[i][0], P[i][1], 14, {190, 210, 255}, a * 3 / 5); addPx(P[i][0], P[i][1], spread(WHITE), a);
    }
  } else if (weatherCode == 0) {                    // breathing sun
    glow(119, 67, 170, {255, 150, 40}, wave(now, 5000) * 60 / 255);
  }
  if (weatherCode == 5) {                           // distant lightning
    uint32_t t = now % 7000;
    int a = t < 90 ? 70 : t > 150 && t < 260 ? 45 : 0;
    if (a) { uint32_t c = spread(RGB{225, 205, 255}); for (int y = 0; y < 150; y++) for (int x = 120 - ROW_HALF[y]; x < 120 + ROW_HALF[y]; x++) addPx(x, y, c, a * (150 - y) / 150); }
  }
}

static void drawWeather(uint32_t now) {
  blitSky(weatherSet ? weatherCode : 2);
  char t[12];
  if (!weatherSet) {
    text(uiFont(), "No weather yet", 120, 152, cap8(12), WHITE, 255, AL_CENTER, 0, 170);
    text(uiFont(), "Waiting for app", 120, 178, cap8(9), INK, 200, AL_CENTER, 0, 150);
    return;
  }
  weatherFx(now);

  static const char SET[] = "0123456789-\xB0" "FC";
  snprintf(t, sizeof t, "%s\xB0", weatherTempStr);
  const int top = 129;
  int x = 120 - numWidth(NUM_TEMP, SET, weatherTempStr) / 2 - 4;   // centre the number; the degree sign hangs
  for (const char* p = t; *p; p++) {
    int i = numIndex(SET, *p);
    if (i >= 0) x += numChar(NUM_TEMP[i], NUM_TEMP_PX, x, top, NUM_TEMP_H, WHITE, {214, 228, 250}, 255);
  }
  char unit[2] = { weatherUnit, 0 };
  text(uiFont(), unit, x - 14, top + NUM_TEMP_H - 6, cap8(11), INK, 210);

  text(uiFont(), weatherName(weatherCode), 120, 195, cap8(10), WHITE, 240, AL_CENTER, 0, 156);
  if (clkH >= 0) { timeLabel(t, sizeof t, true); text(uiFont(), t, 120, 212, cap8(7), INK, 190, AL_CENTER, 0, 100); }
}

// ── Page dots, left to right in swipe order ──────────────────
static void drawPageDots(uint8_t scr, bool clockFace) {
  static const uint8_t ORDER[3] = { SCR_CLOCK, SCR_RADAR, SCR_WEATHER };
  int y = clockFace ? 206 : 229;
  for (int i = 0; i < 3; i++) {
    int x = 120 + (i - 1) * 11;
    if (ORDER[i] == scr) pill(x - 5, y - 2, 10, 5, WHITE, 235); else discAA(x, y, 2, WHITE, 90);
  }
}

// ── Boot splash ──────────────────────────────────────────────
static void drawSplash(float progress) {
  uint32_t now = millis();
  memset(G, 0, 240 * 240 * 2);
  glow(120, 88, 220, TH_BLUE, 60 + wave(now, 2600) / 6);
  int ph = now % 1800;
  for (int k = 0; k < 4; k++) ringAdd(120, 88, (58 + ph * 60 / 1800 - k) * 16, spread(TH_BLUE), (1800 - ph) * (120 - k * 28) / 1800, false);
  uint32_t c = spread(lerpRGB(TH_BLUE, WHITE, 70));
  int a = min(255, (int)(progress * 1200));
  for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) {
    int v = EMBLEM[y * 128 + x];
    if (v > 3) addPx(56 + x, 24 + y, c, v * a >> 8);
  }
  text(&fonts::Orbitron_Light_32, "PROJECT ARGUS", 120, 172, 13 * 8, WHITE, a, AL_CENTER, 1, 176);
  pill(70, 196, 100, 4, {40, 52, 70}, 255);
  int w = (int)(100 * constrain(progress, 0.0f, 1.0f));
  if (w >= 4) pill(70, 196, w, 4, lerpRGB(TH_BLUE, WHITE, 90), 255);
}
