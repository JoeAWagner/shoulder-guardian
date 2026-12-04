// Small anti-aliased renderer for the 240x240 sprite.  Integer maths only in
// the pixel loops - the ESP32-C3 has no floating-point unit.
#pragma once
#include <LovyanGFX.hpp>
#include "assets.h"

static uint16_t* G = nullptr;          // sprite buffer, byte-swapped RGB565

struct RGB { uint8_t r, g, b; };
static const RGB WHITE = {255, 255, 255};

#define PX_MASK 0x07E0F81Fu
static inline uint16_t swp(uint16_t c) { return (uint16_t)((c << 8) | (c >> 8)); }
static inline uint16_t to565(RGB c) { return ((c.r >> 3) << 11) | ((c.g >> 2) << 5) | (c.b >> 3); }
static inline uint32_t spread(uint16_t c) { return (c | ((uint32_t)c << 16)) & PX_MASK; }
static inline uint32_t spread(RGB c) { return spread(to565(c)); }
static inline RGB scaleRGB(RGB c, int k) {          // k: 0..255
  return { (uint8_t)(c.r * k / 255), (uint8_t)(c.g * k / 255), (uint8_t)(c.b * k / 255) };
}
static inline RGB lerpRGB(RGB a, RGB b, int k) {
  return { (uint8_t)(a.r + (b.r - a.r) * k / 255), (uint8_t)(a.g + (b.g - a.g) * k / 255),
           (uint8_t)(a.b + (b.b - a.b) * k / 255) };
}

// Ordered dither: turns an 8-bit alpha into 0..32 without visible banding
static const uint8_t BAYER[4][4] = { {0,4,1,5}, {6,2,7,3}, {1,5,0,4}, {7,3,6,2} };
static inline uint32_t a32(int a, int x, int y) { return (uint32_t)(a + BAYER[y & 3][x & 3]) >> 3; }

// Blend colour over a pixel / add light to a pixel.  a: 0..255
static inline void mixPx(int x, int y, uint32_t c, int a) {
  if ((unsigned)x >= 240 || (unsigned)y >= 240 || a <= 0) return;
  uint16_t* p = G + y * 240 + x;
  uint32_t b = spread(swp(*p));
  b = ((((c - b) * a32(a, x, y)) >> 5) + b) & PX_MASK;
  *p = swp((uint16_t)(b | (b >> 16)));
}
static inline void addPx(int x, int y, uint32_t c, int a) {
  if ((unsigned)x >= 240 || (unsigned)y >= 240 || a <= 0) return;
  uint32_t k = a32(a, x, y);
  if (!k) return;
  uint16_t* p = G + y * 240 + x;
  uint32_t s  = spread(swp(*p)) + (((c * k + 0x02008010u) >> 5) & PX_MASK);
  uint32_t ov = s & 0x08010020u;                    // carry out of each channel
  s = (s | (ov - (ov >> 5))) & PX_MASK;
  *p = swp((uint16_t)(s | (s >> 16)));
}

static uint32_t isqrt32(uint32_t v) {
  uint32_t r = 0, b = 1u << 30;
  while (b > v) b >>= 2;
  while (b) {
    if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
    b >>= 2;
  }
  return r;
}

// ── Full-screen layers ───────────────────────────────────────
// Greyscale light map tinted with one colour; the brightest parts go white.
static void blitMap(const uint8_t* map, RGB c, int bright) {
  static uint16_t lut[4][256];
  static uint32_t key = 0xFFFFFFFF;
  uint32_t k = ((uint32_t)(bright & 255) << 24) | (c.r << 16) | (c.g << 8) | c.b;
  if (k != key) {
    key = k;
    for (int i = 0; i < 256; i++) {
      RGB q = scaleRGB(c, i * bright / 255);
      for (int d = 0; d < 4; d++) {
        static const uint8_t D[4] = {0, 2, 3, 1};   // 2x2 dither
        int r = min(255, q.r + D[d] * 2), g = min(255, q.g + D[d]), b = min(255, q.b + D[d] * 2);
        lut[d][i] = swp(to565({(uint8_t)r, (uint8_t)g, (uint8_t)b}));
      }
    }
  }
  for (int y = 0; y < 240; y++) {
    int h = ROW_HALF[y], x = 120 - h;
    uint16_t* p = G + y * 240 + x;
    const uint16_t* l0 = lut[(y & 1) * 2 + (x & 1)];
    const uint16_t* l1 = lut[(y & 1) * 2 + ((x & 1) ^ 1)];
    for (int i = 0; i < h; i++) { *p++ = l0[*map++]; *p++ = l1[*map++]; }
  }
}

static void blitSky(int code) {
  const uint8_t*  s   = SKY[code];
  const uint16_t* pal = SKY_PAL + code * 256;
  for (int y = 0; y < 240; y++) {
    int h = ROW_HALF[y];
    uint16_t* p = G + y * 240 + 120 - h;
    for (int i = 0; i < h * 2; i++) *p++ = pal[*s++];
  }
}

// Blacks out everything beyond the disc.  The layers above never repaint those
// pixels, so light spilling over the rim would otherwise build up to white.
static void clearRim() {
  for (int y = 0; y < 240; y++) {
    int n = 120 - ROW_HALF[y];
    uint16_t* row = G + y * 240;
    memset(row, 0, n * 2);
    memset(row + 240 - n, 0, n * 2);
  }
}

// ── Shapes ───────────────────────────────────────────────────
// Thin anti-aliased circle that adds light.  r16 is the radius in 1/16 px.
static void ringAdd(int cx, int cy, int r16, uint32_t c, int a, bool upperOnly) {
  if (r16 < 16 || a <= 3) return;
  uint32_t rr = (uint32_t)r16 * r16;
  int lim = (r16 * 181) >> 12;                      // r / sqrt(2), whole pixels
  for (int i = 0; i <= lim; i++) {
    int q = isqrt32(rr - (uint32_t)(i * 16) * (i * 16));
    int w = q >> 4, f = q & 15, a1 = a * f >> 4, a0 = a - a1;
    for (int s = 0; s < 2; s++) {
      if (s && !i) break;
      int d = s ? -i : i;
      addPx(cx + d, cy - w, c, a0);     addPx(cx + d, cy - w - 1, c, a1);
      if (!upperOnly) { addPx(cx + d, cy + w, c, a0); addPx(cx + d, cy + w + 1, c, a1); }
      if (i == lim && w == i) continue;             // diagonal already drawn
      if (upperOnly && d > 0) continue;             // below the sensor
      addPx(cx + w, cy + d, c, a0);     addPx(cx + w + 1, cy + d, c, a1);
      addPx(cx - w, cy + d, c, a0);     addPx(cx - w - 1, cy + d, c, a1);
    }
  }
}

// Soft round light, `size` pixels across
static void glow(int cx, int cy, int size, RGB col, int a) {
  uint32_t c = spread(col), step = (48u << 16) / size;
  int x0 = cx - size / 2, y0 = cy - size / 2;
  for (int j = 0; j < size; j++) {
    const uint8_t* row = GLOW + ((j * step) >> 16) * 48;
    uint32_t sx = 0;
    for (int i = 0; i < size; i++, sx += step) {
      int v = row[sx >> 16] * a >> 8;
      if (v > 1) addPx(x0 + i, y0 + j, c, v);
    }
  }
}

// Solid anti-aliased disc; centre and radius in 1/16 px
static void disc16(int cx, int cy, int r, RGB col, int a) {
  uint32_t c = spread(col);
  int lo = max(0, r - 8), hi = r + 8;
  for (int y = (cy - hi) >> 4; y <= (cy + hi) >> 4; y++)
    for (int x = (cx - hi) >> 4; x <= (cx + hi) >> 4; x++) {
      int dx = x * 16 - cx, dy = y * 16 - cy, dd = dx * dx + dy * dy;
      if (dd >= hi * hi) continue;
      mixPx(x, y, c, dd <= lo * lo ? a : a * (hi - (int)isqrt32(dd)) >> 4);
    }
}
static inline void discAA(int cx, int cy, int r, RGB col, int a = 255) { disc16(cx * 16, cy * 16, r * 16, col, a); }

// Rounded bar with fully round ends
static void pill(int x, int y, int w, int h, RGB col, int a) {
  uint32_t c = spread(col);
  int r = h * 8;                                    // radius in 1/16 px
  for (int j = 0; j < h; j++)
    for (int i = 0; i < w; i++) {
      int px = i * 16 + 8, py = j * 16 + 8 - r;
      int dx = px < r ? r - px : px > w * 16 - r ? px - (w * 16 - r) : 0;
      int d  = isqrt32(dx * dx + py * py);
      int cov = r + 8 - d;
      if (cov > 0) mixPx(x + i, y + j, c, cov >= 16 ? a : a * cov >> 4);
    }
}

// ── Text ─────────────────────────────────────────────────────
// Draws LovyanGFX's 1-bit fonts shrunk with exact area coverage, which gives
// smooth edges at any size.  `cap` is the capital-letter height in 1/8 px.
enum Align : uint8_t { AL_CENTER, AL_LEFT, AL_RIGHT };

static const lgfx::GFXglyph* glyphOf(const lgfx::GFXfont* f, char ch) {
  if ((uint8_t)ch < f->first || (uint8_t)ch > f->last) return nullptr;
  return &f->glyph[(uint8_t)ch - f->first];
}
static int textScale(const lgfx::GFXfont* f, int cap) { return cap * 32 / glyphOf(f, 'H')->height; }  // 1/256
static int textW256(const lgfx::GFXfont* f, const char* s, int sc, int track) {
  int w = 0;
  for (; *s; s++) if (auto g = glyphOf(f, *s)) w += g->xAdvance * sc + track * 256;
  return w - track * 256;
}
static int textWidthPx(const lgfx::GFXfont* f, const char* s, int cap, int track = 0) {
  return textW256(f, s, textScale(f, cap), track) >> 8;
}

static void text(const lgfx::GFXfont* f, const char* s, int x, int cy, int cap, RGB col,
                 int alpha = 255, Align al = AL_CENTER, int track = 0, int maxW = 0) {
  int sc = textScale(f, cap), w = textW256(f, s, sc, track);
  if (maxW && w > maxW * 256) {
    cap = cap * maxW / (w >> 8); sc = textScale(f, cap); w = textW256(f, s, sc, track);
  }
  int pen  = x * 256 - (al == AL_CENTER ? w / 2 : al == AL_RIGHT ? w : 0);
  int base = cy * 256 + cap * 16;
  uint32_t c = spread(col);
  static uint16_t acc[56 * 56];
  for (; *s; s++) {
    auto g = glyphOf(f, *s);
    if (!g) continue;
    int gx = pen + g->xOffset * sc, gy = base + g->yOffset * sc;
    int ox = gx >> 8, oy = gy >> 8;
    int aw = ((gx + g->width * sc) >> 8) - ox + 1, ah = ((gy + g->height * sc) >> 8) - oy + 1;
    if (g->width && aw <= 56 && ah <= 56) {
      memset(acc, 0, aw * ah * 2);
      const uint8_t* bits = f->bitmap + g->bitmapOffset;
      uint32_t bit = 0;
      for (int j = 0; j < g->height; j++) {
        int y0 = gy + j * sc - oy * 256, y1 = y0 + sc;
        for (int i = 0; i < g->width; i++, bit++) {
          if (!(bits[bit >> 3] & (0x80 >> (bit & 7)))) continue;
          int x0 = gx + i * sc - ox * 256, x1 = x0 + sc;
          for (int yy = y0 >> 8; yy * 256 < y1; yy++) {
            int hy = min(y1, yy * 256 + 256) - max(y0, yy * 256);
            for (int xx = x0 >> 8; xx * 256 < x1; xx++) {
              int hx = min(x1, xx * 256 + 256) - max(x0, xx * 256);
              acc[yy * aw + xx] += (hx * hy) >> 8;
            }
          }
        }
      }
      for (int j = 0; j < ah; j++)
        for (int i = 0; i < aw; i++) {
          int v = acc[j * aw + i];
          if (!v) continue;
          v += v >> 2;                              // thin strokes need a little weight
          mixPx(ox + i, oy + j, c, (v > 255 ? 255 : v) * alpha >> 8);
        }
    }
    pen += g->xAdvance * sc + track * 256;
  }
}

// ── Big numerals (pre-rendered), with a vertical colour gradient ──
static int numIndex(const char* set, char ch) { const char* p = strchr(set, ch); return p ? (int)(p - set) : -1; }
static int numWidth(const NumGlyph* gl, const char* set, const char* s) {
  int w = 0;
  for (; *s; s++) { int i = numIndex(set, *s); if (i >= 0) w += gl[i].adv; }
  return w;
}
static int numChar(const NumGlyph& g, const uint8_t* px, int x, int top, int H, RGB c0, RGB c1, int a) {
  const uint8_t* s = px + g.off;
  for (int j = 0; j < g.h; j++) {
    uint32_t c = spread(lerpRGB(c0, c1, constrain((g.y + j) * 255 / H, 0, 255)));
    for (int i = 0; i < g.w; i++, s++)
      if (*s > 6) mixPx(x + g.x + i, top + g.y + j, c, *s * a >> 8);
  }
  return g.adv;
}

static void icon24(int code, int x, int y, int a = 255) {
  const uint16_t* c = ICON_RGB + code * 576;
  const uint8_t*  m = ICON_A + code * 576;
  for (int j = 0; j < 24; j++)
    for (int i = 0; i < 24; i++, c++, m++)
      if (*m > 6) mixPx(x + i, y + j, spread(*c), *m * a >> 8);
}
