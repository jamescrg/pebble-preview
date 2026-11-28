// A stand-in for the Pebble firmware, just big enough to run a watchface on the host.
// The watchface's own C is compiled unchanged against the real pebble.h and linked with this
// file, which draws into a framebuffer and writes each frame to stdout. Commands arrive as
// lines on stdin (see handle_command). server.py builds, runs and relays all of this.
#undef main
#include <unistd.h>
#include <poll.h>
#include <pebble.h>
// pebble.h turns the C library calls a watch lacks into compile errors; this file needs a few.
#undef fwrite
#undef read
#undef vsnprintf
#include <math.h>
#include <stdarg.h>
#include <errno.h>
#include <bits/types/struct_timespec.h>
#include "shim.h"

int clock_gettime(int clock, struct timespec *ts);
int app_main(void);

#define W PBL_DISPLAY_WIDTH
#define H PBL_DISPLAY_HEIGHT
#if defined(PBL_ROUND)
#define IS_ROUND 1
#else
#define IS_ROUND 0
#endif
#if defined(PBL_COLOR)
#define IS_COLOR 1
#else
#define IS_COLOR 0
#endif

// ------------------------------------------------------------------ output --

static void emit(char type, const void *data, uint32_t len) {
  uint8_t head[5] = { type, len, len >> 8, len >> 16, len >> 24 };
  fwrite(head, 1, 5, stdout);
  fwrite(data, 1, len, stdout);
  fflush(stdout);
}

static void event(const char *fmt, ...) {
  char buf[1024];
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  if (n < 0) return;
  if (n >= (int)sizeof(buf)) n = sizeof(buf) - 1;
  emit('E', buf, n);
}

void app_log(uint8_t level, const char *file, int line, const char *fmt, ...) {
  char buf[512];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  event("log %s:%d %s", file, line, buf);
}

// -------------------------------------------------------------------- time --

static long s_time_offset;   // seconds added to the real clock

static void real_now(time_t *seconds, int *ms) {
  struct timespec ts;
  clock_gettime(0, &ts);   // CLOCK_REALTIME
  *seconds = ts.tv_sec + s_time_offset;
  *ms = ts.tv_nsec / 1000000;
}

static int64_t mono_ms(void) {
  struct timespec ts;
  clock_gettime(1, &ts);   // CLOCK_MONOTONIC
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

time_t time(time_t *tloc) {
  time_t s; int ms;
  real_now(&s, &ms);
  if (tloc) *tloc = s;
  return s;
}

uint16_t time_ms(time_t *tloc, uint16_t *out_ms) {
  time_t s; int ms;
  real_now(&s, &ms);
  if (tloc) *tloc = s;
  if (out_ms) *out_ms = ms;
  return ms;
}

time_t time_start_of_today(void) {
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  return now - t->tm_hour * 3600 - t->tm_min * 60 - t->tm_sec;
}

static bool s_24h = false;
bool clock_is_24h_style(void) { return s_24h; }
bool clock_is_timezone_set(void) { return true; }

int32_t sin_lookup(int32_t angle) { return lround(sin(angle * 2 * M_PI / TRIG_MAX_ANGLE) * TRIG_MAX_RATIO); }
int32_t cos_lookup(int32_t angle) { return lround(cos(angle * 2 * M_PI / TRIG_MAX_ANGLE) * TRIG_MAX_RATIO); }
int32_t atan2_lookup(int16_t y, int16_t x) {
  double a = atan2(y, x);
  if (a < 0) a += 2 * M_PI;
  return lround(a * TRIG_MAX_ANGLE / (2 * M_PI));
}

// ------------------------------------------------------------------ timers --

struct AppTimer {
  int64_t due;
  AppTimerCallback cb;
  void *data;
  bool live;
};
#define MAX_TIMERS 64
static AppTimer s_timers[MAX_TIMERS];

AppTimer *app_timer_register(uint32_t ms, AppTimerCallback cb, void *data) {
  for (int i = 0; i < MAX_TIMERS; i++) {
    if (!s_timers[i].live) {
      s_timers[i] = (AppTimer){ mono_ms() + ms, cb, data, true };
      return &s_timers[i];
    }
  }
  return NULL;
}
bool app_timer_reschedule(AppTimer *t, uint32_t ms) {
  if (!t || !t->live) return false;
  t->due = mono_ms() + ms;
  return true;
}
void app_timer_cancel(AppTimer *t) { if (t) t->live = false; }

// ------------------------------------------------------------- framebuffer --

static uint8_t s_fb[H][W];   // GColor8 argb
static struct { GColor fill, stroke, text; int sw; bool aa; int ox, oy; } s_gs;
static bool s_dirty = true;
static int s_obstruct;   // pixels hidden at the bottom by Timeline Quick View

struct GContext { int unused; };
static GContext s_ctx;

#if !IS_COLOR
static uint8_t bw(GColor c) {
  return (c.r * 3 + c.g * 6 + c.b >= 15) ? GColorWhiteARGB8 : GColorBlackARGB8;
}
#endif

// Paints one pixel with `cov` (0..1) of it covered. Coordinates are in layer space.
static void px(int x, int y, GColor c, float cov) {
  x += s_gs.ox; y += s_gs.oy;
  if (x < 0 || y < 0 || x >= W || y >= H || c.a == 0) return;
#if IS_COLOR
  if (!s_gs.aa) { if (cov < 0.5f) return; cov = 1; }
  if (cov <= 0.02f) return;
  if (cov >= 0.98f) { s_fb[y][x] = c.argb | 0xC0; return; }
  GColor d = { .argb = s_fb[y][x] };
  d.r = lroundf(d.r + (c.r - d.r) * cov);
  d.g = lroundf(d.g + (c.g - d.g) * cov);
  d.b = lroundf(d.b + (c.b - d.b) * cov);
  d.a = 3;
  s_fb[y][x] = d.argb;
#else
  if (cov < 0.5f) return;
  s_fb[y][x] = bw(c);
#endif
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

void graphics_context_set_stroke_color(GContext *ctx, GColor c) { s_gs.stroke = c; }
void graphics_context_set_fill_color(GContext *ctx, GColor c) { s_gs.fill = c; }
void graphics_context_set_text_color(GContext *ctx, GColor c) { s_gs.text = c; }
void graphics_context_set_antialiased(GContext *ctx, bool on) { s_gs.aa = on; }
void graphics_context_set_stroke_width(GContext *ctx, uint8_t w) { s_gs.sw = w ? w : 1; }
void graphics_context_set_compositing_mode(GContext *ctx, GCompOp mode) {}

void graphics_draw_pixel(GContext *ctx, GPoint p) { px(p.x, p.y, s_gs.stroke, 1); }

// How far a rounded corner of the given radius cuts into row `i` (0 = the outermost row).
static int corner_inset(int radius, int i) {
  if (i >= radius) return 0;
  float dy = radius - i;
  return (int)ceilf(radius - sqrtf(radius * radius - dy * dy) - 0.001f);
}

static void fill_rect(GRect r, int radius, GCornerMask corners, GColor c) {
  int w = r.size.w, h = r.size.h;
  if (w <= 0 || h <= 0) return;
  if (radius > w / 2) radius = w / 2;
  if (radius > h / 2) radius = h / 2;
  for (int j = 0; j < h; j++) {
    int top = corner_inset(radius, j), bot = corner_inset(radius, h - 1 - j);
    int left = 0, right = 0;
    if (corners & GCornerTopLeft) left = top;
    if (corners & GCornerBottomLeft && bot > left) left = bot;
    if (corners & GCornerTopRight) right = top;
    if (corners & GCornerBottomRight && bot > right) right = bot;
    for (int i = left; i < w - right; i++) px(r.origin.x + i, r.origin.y + j, c, 1);
    // with antialiasing the pixel a corner cuts off last is blended rather than dropped
    if (left > 0 && left < radius) px(r.origin.x + left - 1, r.origin.y + j, c, 0.4f);
    if (right > 0 && right < radius) px(r.origin.x + w - right, r.origin.y + j, c, 0.4f);
  }
}

void graphics_fill_rect(GContext *ctx, GRect rect, uint16_t radius, GCornerMask corners) {
  fill_rect(rect, corners == GCornerNone ? 0 : radius, corners, s_gs.fill);
}

// Pebble strokes a line by dragging a round brush of radius sw/2 along it, pixel centre to
// pixel centre, so every pixel whose centre is within that radius is fully inked (a 2-wide
// stroke comes out three pixels across) and the ones just beyond are blended in.
static float stroke_cov(float dist, int sw) {
  float r = sw / 2.0f;
  return dist <= r ? 1 : clamp01(1 - (dist - r) * 2);
}

static void stroke_line(float x0, float y0, float x1, float y1, int sw, GColor c) {
  float hw = sw / 2.0f;
  x0 += 0.5f; y0 += 0.5f; x1 += 0.5f; y1 += 0.5f;
  float dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
  int minx = floorf(fminf(x0, x1) - hw - 1), maxx = ceilf(fmaxf(x0, x1) + hw + 1);
  int miny = floorf(fminf(y0, y1) - hw - 1), maxy = ceilf(fmaxf(y0, y1) + hw + 1);
  for (int y = miny; y <= maxy; y++) {
    for (int x = minx; x <= maxx; x++) {
      float px_ = x + 0.5f, py_ = y + 0.5f;
      float t = len2 > 0 ? ((px_ - x0) * dx + (py_ - y0) * dy) / len2 : 0;
      t = clamp01(t);
      float ex = px_ - (x0 + t * dx), ey = py_ - (y0 + t * dy);
      float cov = stroke_cov(sqrtf(ex * ex + ey * ey), sw);
      if (cov > 0) px(x, y, c, cov);
    }
  }
}

void graphics_draw_line(GContext *ctx, GPoint p0, GPoint p1) {
  stroke_line(p0.x, p0.y, p1.x, p1.y, s_gs.sw, s_gs.stroke);
}

void graphics_draw_rect(GContext *ctx, GRect r) {
  int x0 = r.origin.x, y0 = r.origin.y, x1 = x0 + r.size.w - 1, y1 = y0 + r.size.h - 1;
  if (r.size.w <= 0 || r.size.h <= 0) return;
  stroke_line(x0, y0, x1, y0, s_gs.sw, s_gs.stroke);
  stroke_line(x1, y0, x1, y1, s_gs.sw, s_gs.stroke);
  stroke_line(x1, y1, x0, y1, s_gs.sw, s_gs.stroke);
  stroke_line(x0, y1, x0, y0, s_gs.sw, s_gs.stroke);
}

void graphics_draw_round_rect(GContext *ctx, GRect r, uint16_t radius) {
  // outline = filled rounded rect minus a smaller one would overwrite the inside, so trace it
  int w = r.size.w, h = r.size.h;
  for (int j = 0; j < h; j++) {
    int in = corner_inset(radius, j);
    int in2 = corner_inset(radius, h - 1 - j);
    if (in2 > in) in = in2;
    int prev = (j == 0 || j == h - 1) ? w : 0;
    if (j > 0 && j < h - 1) {
      int a = corner_inset(radius, j - 1), b = corner_inset(radius, h - j);
      prev = a > b ? a : b;
      int nxt_a = corner_inset(radius, j + 1), nxt_b = corner_inset(radius, h - 2 - j);
      int nxt = nxt_a > nxt_b ? nxt_a : nxt_b;
      if (nxt > prev) prev = nxt;
    }
    int span = prev > in ? prev - in : 1;
    if (j == 0 || j == h - 1) span = w - 2 * in;
    for (int i = 0; i < span && in + i < w; i++) {
      px(r.origin.x + in + i, r.origin.y + j, s_gs.stroke, 1);
      px(r.origin.x + w - 1 - in - i, r.origin.y + j, s_gs.stroke, 1);
    }
  }
}

void graphics_fill_circle(GContext *ctx, GPoint p, uint16_t radius) {
  // measured against the emulator: the edge falls a little under half a pixel past the radius
  float cx = p.x + 0.5f, cy = p.y + 0.5f, r = radius + 0.4f;
  for (int y = p.y - radius - 1; y <= p.y + radius + 1; y++) {
    for (int x = p.x - radius - 1; x <= p.x + radius + 1; x++) {
      float d = hypotf(x + 0.5f - cx, y + 0.5f - cy);
      float cov = clamp01((r - d) * 2 + 0.5f);
      if (cov > 0) px(x, y, s_gs.fill, cov);
    }
  }
}

// A ring of radius `radius` about (cx, cy), optionally limited to an arc (angles in radians,
// clockwise from 12 o'clock).
static void stroke_ring(float cx, float cy, float radius, int sw, GColor c, bool arc, float a0, float a1) {
  float hw = sw / 2.0f, even = (sw & 1) ? 0 : 0.5f;
  cx += 0.5f; cy += 0.5f;
  int reach = ceilf(radius + hw + 1);
  float ex0 = cx + sinf(a0) * radius, ey0 = cy - cosf(a0) * radius;
  float ex1 = cx + sinf(a1) * radius, ey1 = cy - cosf(a1) * radius;
  for (int y = floorf(cy) - reach; y <= floorf(cy) + reach; y++) {
    for (int x = floorf(cx) - reach; x <= floorf(cx) + reach; x++) {
      float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      // unlike lines, rings come out sw pixels across; an even width sits half a pixel outwards
      float cov = clamp01(hw - fabsf(hypotf(dx, dy) - radius - even) + 0.5f);
      if (cov <= 0) continue;
      if (arc) {
        float a = atan2f(dx, -dy);
        while (a < a0) a += 2 * M_PI;
        while (a - 2 * M_PI >= a0) a -= 2 * M_PI;
        if (a > a1) {
          // past the ends: round caps
          float d0 = hypotf(x + 0.5f - ex0, y + 0.5f - ey0), d1 = hypotf(x + 0.5f - ex1, y + 0.5f - ey1);
          cov = clamp01(hw - fminf(d0, d1) + 0.5f);
          if (cov <= 0) continue;
        }
      }
      px(x, y, c, cov);
    }
  }
}

void graphics_draw_circle(GContext *ctx, GPoint p, uint16_t radius) {
  stroke_ring(p.x, p.y, radius, s_gs.sw, s_gs.stroke, false, 0, 0);
}

void graphics_draw_arc(GContext *ctx, GRect rect, GOvalScaleMode mode, int32_t angle_start, int32_t angle_end) {
  int d = rect.size.w < rect.size.h ? rect.size.w : rect.size.h;
  float radius = (d - 1) / 2.0f;
  float cx = rect.origin.x + (rect.size.w - 1) / 2.0f, cy = rect.origin.y + (rect.size.h - 1) / 2.0f;
  if (angle_end - angle_start >= TRIG_MAX_ANGLE) {
    stroke_ring(cx, cy, radius, s_gs.sw, s_gs.stroke, false, 0, 0);
    return;
  }
  float a0 = angle_start * 2 * M_PI / TRIG_MAX_ANGLE, a1 = angle_end * 2 * M_PI / TRIG_MAX_ANGLE;
  stroke_ring(cx, cy, radius, s_gs.sw, s_gs.stroke, true, a0, a1);
}

// ------------------------------------------------------------------- paths --

GPath *gpath_create(const GPathInfo *init) {
  GPath *p = calloc(1, sizeof(GPath));
  p->num_points = init->num_points;
  p->points = init->points;
  return p;
}
void gpath_destroy(GPath *p) { free(p); }
void gpath_rotate_to(GPath *p, int32_t angle) { p->rotation = angle; }
void gpath_move_to(GPath *p, GPoint point) { p->offset = point; }

static int path_points(GPath *path, float *xs, float *ys, int max) {
  int n = path->num_points < (uint32_t)max ? (int)path->num_points : max;
  float a = path->rotation * 2 * M_PI / TRIG_MAX_ANGLE, s = sinf(a), c = cosf(a);
  for (int i = 0; i < n; i++) {
    float x = path->points[i].x, y = path->points[i].y;
    xs[i] = x * c - y * s + path->offset.x;
    ys[i] = x * s + y * c + path->offset.y;
  }
  return n;
}

void gpath_draw_filled(GContext *ctx, GPath *path) {
  float xs[64], ys[64];
  int n = path_points(path, xs, ys, 64);
  if (n < 3) return;
  float minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
  for (int i = 1; i < n; i++) {
    minx = fminf(minx, xs[i]); maxx = fmaxf(maxx, xs[i]);
    miny = fminf(miny, ys[i]); maxy = fmaxf(maxy, ys[i]);
  }
  for (int y = floorf(miny) - 1; y <= ceilf(maxy) + 1; y++) {
    for (int x = floorf(minx) - 1; x <= ceilf(maxx) + 1; x++) {
      int hits = 0;
      for (int sy = 0; sy < 4; sy++) {
        for (int sx = 0; sx < 4; sx++) {
          // vertices sit on pixel centres, so sample in that frame
          float px_ = x - 0.5f + (sx + 0.5f) / 4, py_ = y - 0.5f + (sy + 0.5f) / 4;
          bool in = false;
          for (int i = 0, j = n - 1; i < n; j = i++) {
            if ((ys[i] > py_) != (ys[j] > py_) &&
                px_ < (xs[j] - xs[i]) * (py_ - ys[i]) / (ys[j] - ys[i]) + xs[i]) in = !in;
          }
          hits += in;
        }
      }
      if (hits) px(x, y, s_gs.fill, hits / 16.0f);
    }
  }
}

static void path_outline(GPath *path, bool closed) {
  float xs[64], ys[64];
  int n = path_points(path, xs, ys, 64);
  for (int i = 0; i + 1 < n; i++) stroke_line(xs[i], ys[i], xs[i + 1], ys[i + 1], s_gs.sw, s_gs.stroke);
  if (closed && n > 2) stroke_line(xs[n - 1], ys[n - 1], xs[0], ys[0], s_gs.sw, s_gs.stroke);
}
void gpath_draw_outline(GContext *ctx, GPath *path) { path_outline(path, true); }
void gpath_draw_outline_open(GContext *ctx, GPath *path) { path_outline(path, false); }

// ------------------------------------------------------------------- fonts --

struct FontInfo { int unused; };

GFont fonts_get_system_font(const char *key) {
  for (int i = 0; i < shim_font_count; i++) {
    if (shim_fonts[i].key && !strcmp(shim_fonts[i].key, key)) return (GFont)&shim_fonts[i];
  }
  event("warn no system font %s", key);
  return shim_font_count ? (GFont)&shim_fonts[0] : NULL;
}
ResHandle resource_get_handle(uint32_t id) { return (ResHandle)(uintptr_t)id; }
GFont fonts_load_custom_font(ResHandle handle) {
  uint32_t id = (uintptr_t)handle;
  for (int i = 0; i < shim_font_count; i++) {
    if (!shim_fonts[i].key && shim_fonts[i].res_id == id) return (GFont)&shim_fonts[i];
  }
  event("warn no font resource %u", id);
  return shim_font_count ? (GFont)&shim_fonts[0] : NULL;
}
void fonts_unload_custom_font(GFont font) {}

static const ShimGlyph *find_glyph(const ShimFont *f, uint32_t cp) {
  for (int i = 0; i < f->nglyphs; i++) if (f->glyphs[i].cp == cp) return &f->glyphs[i];
  return NULL;
}

static uint32_t next_cp(const char **s) {
  const unsigned char *p = (const unsigned char *)*s;
  uint32_t cp = *p++;
  int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
  if (extra) cp &= 0x3F >> extra;
  while (extra-- && (*p & 0xC0) == 0x80) cp = cp << 6 | (*p++ & 0x3F);
  *s = (const char *)p;
  return cp;
}

static int line_width(const ShimFont *f, const char *s, const char *end) {
  int w = 0;
  while (s < end) {
    const ShimGlyph *g = find_glyph(f, next_cp(&s));
    if (g) w += g->adv;
  }
  return w;
}

// Splits text into lines at newlines and, where a line is too wide for the box, at spaces.
static const char *line_end(const ShimFont *f, const char *s, int max_w, const char **next) {
  const char *p = s, *last_space = NULL;
  int w = 0;
  while (*p && *p != '\n') {
    const char *q = p;
    uint32_t cp = next_cp(&q);
    const ShimGlyph *g = find_glyph(f, cp);
    int adv = g ? g->adv : 0;
    if (w + adv > max_w && last_space) { *next = last_space + 1; return last_space; }
    if (cp == ' ') last_space = p;
    w += adv;
    p = q;
  }
  *next = *p ? p + 1 : p;
  return p;
}

GSize graphics_text_layout_get_content_size(const char *text, GFont const font, const GRect box,
                                            const GTextOverflowMode overflow, const GTextAlignment align) {
  const ShimFont *f = (const ShimFont *)font;
  if (!f || !text) return GSize(0, 0);
  int w = 0, lines = 0;
  for (const char *s = text; *s;) {
    const char *next, *end = line_end(f, s, box.size.w, &next);
    int lw = line_width(f, s, end);
    if (lw > w) w = lw;
    lines++;
    s = next;
  }
  return GSize(w, lines * f->height);
}
GSize graphics_text_layout_get_content_size_with_attributes(const char *text, GFont const font, const GRect box,
    const GTextOverflowMode overflow, const GTextAlignment align, GTextAttributes *attrs) {
  return graphics_text_layout_get_content_size(text, font, box, overflow, align);
}

void graphics_draw_text(GContext *ctx, const char *text, GFont const font, const GRect box,
                        const GTextOverflowMode overflow, const GTextAlignment align,
                        GTextAttributes *attrs) {
  const ShimFont *f = (const ShimFont *)font;
  if (!f || !text) return;
  int y = box.origin.y;
  for (const char *s = text; *s; y += f->height) {
    const char *next, *end = line_end(f, s, box.size.w, &next);
    int lw = line_width(f, s, end);
    int x = box.origin.x;
    if (align == GTextAlignmentCenter) x += (box.size.w - lw) / 2;
    else if (align == GTextAlignmentRight) x += box.size.w - lw;
    while (s < end) {
      const ShimGlyph *g = find_glyph(f, next_cp(&s));
      if (!g) continue;
      for (int j = 0; j < g->h; j++) {
        int py = y + g->top + j;
        if (py < box.origin.y || py >= box.origin.y + box.size.h) continue;
        for (int i = 0; i < g->w; i++) {
          int bit = j * g->w + i;
          if (!(g->bits[bit / 8] >> (bit % 8) & 1)) continue;
          int pxx = x + g->left + i;
          if (pxx < box.origin.x || pxx >= box.origin.x + box.size.w) continue;
          px(pxx, py, s_gs.text, 1);
        }
      }
      x += g->adv;
    }
    s = next;
  }
}

// ----------------------------------------------------------------- bitmaps --

struct GBitmap { bool captured; };
static GBitmap s_fb_bitmap;
#if !IS_COLOR
#define ROW_BYTES (((W + 31) / 32) * 4)
static uint8_t s_packed[H][ROW_BYTES];
#endif

GBitmap *graphics_capture_frame_buffer(GContext *ctx) {
  if (s_fb_bitmap.captured) return NULL;
  s_fb_bitmap.captured = true;
#if !IS_COLOR
  memset(s_packed, 0, sizeof(s_packed));
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      if (s_fb[y][x] == GColorWhiteARGB8) s_packed[y][x / 8] |= 1 << (x % 8);
    }
  }
#endif
  return &s_fb_bitmap;
}
GBitmap *graphics_capture_frame_buffer_format(GContext *ctx, GBitmapFormat format) {
  return graphics_capture_frame_buffer(ctx);
}
bool graphics_release_frame_buffer(GContext *ctx, GBitmap *bitmap) {
  if (!s_fb_bitmap.captured) return false;
  s_fb_bitmap.captured = false;
#if !IS_COLOR
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      s_fb[y][x] = (s_packed[y][x / 8] >> (x % 8) & 1) ? GColorWhiteARGB8 : GColorBlackARGB8;
    }
  }
#endif
  return true;
}
bool graphics_frame_buffer_is_captured(GContext *ctx) { return s_fb_bitmap.captured; }
GRect gbitmap_get_bounds(const GBitmap *bitmap) { return GRect(0, 0, W, H); }
GBitmapFormat gbitmap_get_format(const GBitmap *bitmap) {
  return IS_COLOR ? (IS_ROUND ? GBitmapFormat8BitCircular : GBitmapFormat8Bit) : GBitmapFormat1Bit;
}
uint16_t gbitmap_get_bytes_per_row(const GBitmap *bitmap) {
#if IS_COLOR
  return W;
#else
  return ROW_BYTES;
#endif
}
uint8_t *gbitmap_get_data(const GBitmap *bitmap) {
#if IS_COLOR
  return &s_fb[0][0];
#else
  return &s_packed[0][0];
#endif
}
GBitmapDataRowInfo gbitmap_get_data_row_info(const GBitmap *bitmap, uint16_t y) {
  int min_x = 0, max_x = W - 1;
#if IS_ROUND
  float r = W / 2.0f, dy = y + 0.5f - r;
  float half = dy * dy < r * r ? sqrtf(r * r - dy * dy) : 0;
  min_x = (int)ceilf(r - half - 0.5f);
  max_x = (int)floorf(r + half - 0.5f);
  if (min_x < 0) min_x = 0;
  if (max_x > W - 1) max_x = W - 1;
#endif
#if IS_COLOR
  return (GBitmapDataRowInfo){ .data = s_fb[y], .min_x = min_x, .max_x = max_x };
#else
  return (GBitmapDataRowInfo){ .data = s_packed[y], .min_x = min_x, .max_x = max_x };
#endif
}

// ------------------------------------------------------- layers and window --

struct Layer {
  GRect frame;
  LayerUpdateProc proc;
  Layer *parent, *child, *next;
  bool hidden;
};
struct Window {
  Layer root;
  WindowHandlers handlers;
  GColor bg;
};
static Window *s_top;

Layer *layer_create(GRect frame) {
  Layer *l = calloc(1, sizeof(Layer));
  l->frame = frame;
  return l;
}
void layer_destroy(Layer *l) { if (l) { layer_remove_from_parent(l); free(l); } }
void layer_mark_dirty(Layer *l) { s_dirty = true; }
void layer_set_update_proc(Layer *l, LayerUpdateProc proc) { l->proc = proc; }
void layer_set_frame(Layer *l, GRect frame) { l->frame = frame; s_dirty = true; }
GRect layer_get_frame(const Layer *l) { return l->frame; }
GRect layer_get_bounds(const Layer *l) { return GRect(0, 0, l->frame.size.w, l->frame.size.h); }
void layer_set_bounds(Layer *l, GRect bounds) { l->frame.size = bounds.size; s_dirty = true; }
void layer_set_hidden(Layer *l, bool hidden) { l->hidden = hidden; s_dirty = true; }
bool layer_get_hidden(const Layer *l) { return l->hidden; }
void layer_add_child(Layer *parent, Layer *child) {
  layer_remove_from_parent(child);
  child->parent = parent;
  Layer **slot = &parent->child;
  while (*slot) slot = &(*slot)->next;
  *slot = child;
  s_dirty = true;
}
void layer_remove_from_parent(Layer *child) {
  if (!child->parent) return;
  for (Layer **slot = &child->parent->child; *slot; slot = &(*slot)->next) {
    if (*slot == child) { *slot = child->next; break; }
  }
  child->parent = child->next = NULL;
  s_dirty = true;
}
#ifndef layer_get_unobstructed_bounds   // a macro on the oldest platform
GRect layer_get_unobstructed_bounds(const Layer *l) {
  GRect b = layer_get_bounds(l);
  // the frame's position on screen
  int top = 0;
  for (const Layer *p = l; p; p = p->parent) top += p->frame.origin.y;
  int visible = H - s_obstruct - top;
  if (visible < b.size.h) b.size.h = visible < 0 ? 0 : visible;
  return b;
}
#endif

Window *window_create(void) {
  Window *w = calloc(1, sizeof(Window));
  w->root.frame = GRect(0, 0, W, H);
  w->bg = GColorWhite;
  return w;
}
void window_destroy(Window *w) {
  if (!w) return;
  if (s_top == w) {
    if (w->handlers.disappear) w->handlers.disappear(w);
    if (w->handlers.unload) w->handlers.unload(w);
    s_top = NULL;
  }
  free(w);
}
void window_set_window_handlers(Window *w, WindowHandlers handlers) { w->handlers = handlers; }
void window_set_background_color(Window *w, GColor c) { w->bg = c; s_dirty = true; }
Layer *window_get_root_layer(const Window *w) { return (Layer *)&w->root; }
void window_stack_push(Window *w, bool animated) {
  s_top = w;
  if (w->handlers.load) w->handlers.load(w);
  if (w->handlers.appear) w->handlers.appear(w);
  s_dirty = true;
}
Window *window_stack_get_top_window(void) { return s_top; }

static void draw_layer(Layer *l, int ox, int oy) {
  if (l->hidden) return;
  ox += l->frame.origin.x; oy += l->frame.origin.y;
  if (l->proc) {
    s_gs.fill = GColorWhite; s_gs.stroke = GColorBlack; s_gs.text = GColorWhite;
    s_gs.sw = 1; s_gs.aa = true; s_gs.ox = ox; s_gs.oy = oy;
    l->proc(l, &s_ctx);
  }
  for (Layer *c = l->child; c; c = c->next) draw_layer(c, ox, oy);
}

static void render(void) {
  s_dirty = false;
  if (!s_top) return;
  uint8_t bg = IS_COLOR ? (s_top->bg.argb | 0xC0) : 0;
#if !IS_COLOR
  bg = bw(s_top->bg);
#endif
  memset(s_fb, bg, sizeof(s_fb));
  draw_layer(&s_top->root, 0, 0);
  if (s_fb_bitmap.captured) graphics_release_frame_buffer(&s_ctx, &s_fb_bitmap);

  static uint8_t out[5 + W * H];
  out[0] = W & 0xFF; out[1] = W >> 8; out[2] = H & 0xFF; out[3] = H >> 8;
  out[4] = (IS_ROUND ? 1 : 0) | (IS_COLOR ? 2 : 0);
  memcpy(out + 5, s_fb, W * H);
  // Timeline Quick View covers the bottom of the screen
  for (int y = H - s_obstruct; y < H; y++) {
    if (y < 0) continue;
    memset(out + 5 + y * W, y == H - s_obstruct ? GColorBlackARGB8 : (IS_COLOR ? GColorLightGrayARGB8 : GColorWhiteARGB8), W);
  }
  emit('F', out, sizeof(out));
}

// ---------------------------------------------------------------- services --

static TickHandler s_tick_handler;
static TimeUnits s_tick_units;
static struct tm s_last_tm;
void tick_timer_service_subscribe(TimeUnits units, TickHandler handler) {
  s_tick_units = units;
  s_tick_handler = handler;
  time_t now = time(NULL);
  s_last_tm = *localtime(&now);
}
void tick_timer_service_unsubscribe(void) { s_tick_handler = NULL; }

static void check_tick(bool force) {
  if (!s_tick_handler) return;
  time_t now = time(NULL);
  struct tm t = *localtime(&now);
  TimeUnits changed = 0;
  if (t.tm_sec != s_last_tm.tm_sec) changed |= SECOND_UNIT;
  if (t.tm_min != s_last_tm.tm_min) changed |= MINUTE_UNIT;
  if (t.tm_hour != s_last_tm.tm_hour) changed |= HOUR_UNIT;
  if (t.tm_mday != s_last_tm.tm_mday) changed |= DAY_UNIT;
  if (t.tm_mon != s_last_tm.tm_mon) changed |= MONTH_UNIT;
  if (t.tm_year != s_last_tm.tm_year) changed |= YEAR_UNIT;
  if (force) changed |= s_tick_units;
  s_last_tm = t;
  if (changed & s_tick_units) s_tick_handler(&t, changed);
}

static BatteryChargeState s_battery = { .charge_percent = 80 };
static BatteryStateHandler s_battery_handler;
BatteryChargeState battery_state_service_peek(void) { return s_battery; }
void battery_state_service_subscribe(BatteryStateHandler handler) { s_battery_handler = handler; }
void battery_state_service_unsubscribe(void) { s_battery_handler = NULL; }

static bool s_connected = true;
static ConnectionHandlers s_conn_handlers;
bool connection_service_peek_pebble_app_connection(void) { return s_connected; }
bool connection_service_peek_pebblekit_connection(void) { return s_connected; }
void connection_service_subscribe(ConnectionHandlers handlers) { s_conn_handlers = handlers; }
void connection_service_unsubscribe(void) { s_conn_handlers = (ConnectionHandlers){ 0 }; }
bool bluetooth_connection_service_peek(void) { return s_connected; }

static UnobstructedAreaHandlers s_area_handlers;
static void *s_area_context;
#ifndef unobstructed_area_service_subscribe
void unobstructed_area_service_subscribe(UnobstructedAreaHandlers handlers, void *context) {
  s_area_handlers = handlers;
  s_area_context = context;
}
void unobstructed_area_service_unsubscribe(void) { s_area_handlers = (UnobstructedAreaHandlers){ 0 }; }
#endif

static bool s_quiet;
#ifndef quiet_time_is_active
bool quiet_time_is_active(void) { return s_quiet; }
#endif

void vibes_short_pulse(void) { event("vibe short"); }
void vibes_long_pulse(void) { event("vibe long"); }
void vibes_double_pulse(void) { event("vibe double"); }
void vibes_cancel(void) {}
void vibes_enqueue_custom_pattern(VibePattern pattern) { event("vibe custom"); }
void light_enable_interaction(void) {}
void light_enable(bool enable) {}

static int s_steps = 4321;
HealthValue health_service_sum_today(HealthMetric metric) {
  return metric == HealthMetricStepCount && s_steps >= 0 ? s_steps : 0;
}
HealthServiceAccessibilityMask health_service_metric_accessible(HealthMetric metric, time_t start, time_t end) {
  return metric == HealthMetricStepCount && s_steps >= 0 ? HealthServiceAccessibilityMaskAvailable
                                                          : HealthServiceAccessibilityMaskNotAvailable;
}

// ----------------------------------------------------------------- persist --

typedef struct { uint32_t key; int size; uint8_t data[256]; bool used; } PersistEntry;
static PersistEntry s_persist[64];
static PersistEntry *persist_find(uint32_t key, bool create) {
  for (int i = 0; i < 64; i++) if (s_persist[i].used && s_persist[i].key == key) return &s_persist[i];
  if (!create) return NULL;
  for (int i = 0; i < 64; i++) {
    if (!s_persist[i].used) { s_persist[i].used = true; s_persist[i].key = key; return &s_persist[i]; }
  }
  return NULL;
}
bool persist_exists(const uint32_t key) { return persist_find(key, false) != NULL; }
int persist_get_size(const uint32_t key) { PersistEntry *e = persist_find(key, false); return e ? e->size : E_DOES_NOT_EXIST; }
int persist_read_data(const uint32_t key, void *buffer, const size_t size) {
  PersistEntry *e = persist_find(key, false);
  if (!e) return E_DOES_NOT_EXIST;
  int n = e->size < (int)size ? e->size : (int)size;
  memcpy(buffer, e->data, n);
  return n;
}
int persist_write_data(const uint32_t key, const void *data, const size_t size) {
  PersistEntry *e = persist_find(key, true);
  if (!e) return E_OUT_OF_STORAGE;
  e->size = size < sizeof(e->data) ? (int)size : (int)sizeof(e->data);
  memcpy(e->data, data, e->size);
  return e->size;
}
int32_t persist_read_int(const uint32_t key) { int32_t v = 0; persist_read_data(key, &v, sizeof(v)); return v; }
status_t persist_write_int(const uint32_t key, const int32_t value) { return persist_write_data(key, &value, sizeof(value)); }
bool persist_read_bool(const uint32_t key) { return persist_read_int(key) != 0; }
status_t persist_write_bool(const uint32_t key, const bool value) { return persist_write_int(key, value); }
int persist_read_string(const uint32_t key, char *buffer, const size_t size) {
  int n = persist_read_data(key, buffer, size);
  if (n > 0) buffer[n < (int)size ? n : (int)size - 1] = 0;
  return n;
}
int persist_write_string(const uint32_t key, const char *s) { return persist_write_data(key, s, strlen(s) + 1); }
status_t persist_delete(const uint32_t key) {
  PersistEntry *e = persist_find(key, false);
  if (e) e->used = false;
  return S_SUCCESS;
}

// ------------------------------------------------------------- app message --

// Tuples are kept in fixed slots; only integers are supported, which is all a settings
// page or a weather update needs.
typedef struct __attribute__((__packed__)) { Tuple tuple; int32_t value; } IntTuple;   // the value follows the header directly
#define MAX_TUPLES 32
static IntTuple s_inbox[MAX_TUPLES];
static int s_inbox_len;
static IntTuple s_outbox[MAX_TUPLES];
static int s_outbox_len;
static DictionaryIterator s_iter;
static AppMessageInboxReceived s_inbox_handler;
static void *s_message_context;
static char s_pending[16][512];   // messages that arrived before the app was listening
static int s_pending_len;

static void set_tuple(IntTuple *t, uint32_t key, int32_t value) {
  t->tuple.key = key;
  t->tuple.type = TUPLE_INT;
  t->tuple.length = 4;
  t->value = value;
}

AppMessageResult app_message_open(const uint32_t in, const uint32_t out) { return APP_MSG_OK; }
void *app_message_set_context(void *context) { void *old = s_message_context; s_message_context = context; return old; }
AppMessageInboxReceived app_message_register_inbox_received(AppMessageInboxReceived cb) {
  AppMessageInboxReceived old = s_inbox_handler;
  s_inbox_handler = cb;
  return old;
}
AppMessageInboxDropped app_message_register_inbox_dropped(AppMessageInboxDropped cb) { return NULL; }
AppMessageOutboxSent app_message_register_outbox_sent(AppMessageOutboxSent cb) { return NULL; }
AppMessageOutboxFailed app_message_register_outbox_failed(AppMessageOutboxFailed cb) { return NULL; }
AppMessageResult app_message_outbox_begin(DictionaryIterator **iter) {
  if (!s_connected) return APP_MSG_NOT_CONNECTED;
  s_outbox_len = 0;
  *iter = &s_iter;
  return APP_MSG_OK;
}
static DictionaryResult out_int(uint32_t key, int32_t value) {
  if (s_outbox_len >= MAX_TUPLES) return DICT_NOT_ENOUGH_STORAGE;
  set_tuple(&s_outbox[s_outbox_len++], key, value);
  return DICT_OK;
}
DictionaryResult dict_write_uint8(DictionaryIterator *i, const uint32_t key, const uint8_t v) { return out_int(key, v); }
DictionaryResult dict_write_uint16(DictionaryIterator *i, const uint32_t key, const uint16_t v) { return out_int(key, v); }
DictionaryResult dict_write_uint32(DictionaryIterator *i, const uint32_t key, const uint32_t v) { return out_int(key, v); }
DictionaryResult dict_write_int8(DictionaryIterator *i, const uint32_t key, const int8_t v) { return out_int(key, v); }
DictionaryResult dict_write_int16(DictionaryIterator *i, const uint32_t key, const int16_t v) { return out_int(key, v); }
DictionaryResult dict_write_int32(DictionaryIterator *i, const uint32_t key, const int32_t v) { return out_int(key, v); }
DictionaryResult dict_write_cstring(DictionaryIterator *i, const uint32_t key, const char *const s) { return out_int(key, 0); }
uint32_t dict_write_end(DictionaryIterator *i) { return 0; }
AppMessageResult app_message_outbox_send(void) {
  char buf[800] = "outbox";
  int n = strlen(buf);
  for (int i = 0; i < s_outbox_len; i++) {
    n += snprintf(buf + n, sizeof(buf) - n, " %u=%d", (unsigned)s_outbox[i].tuple.key, (int)s_outbox[i].value);
  }
  event("%s", buf);
  return APP_MSG_OK;
}
Tuple *dict_find(const DictionaryIterator *iter, const uint32_t key) {
  for (int i = 0; i < s_inbox_len; i++) if (s_inbox[i].tuple.key == key) return &s_inbox[i].tuple;
  return NULL;
}
static int s_read_pos;
Tuple *dict_read_first(DictionaryIterator *iter) { s_read_pos = 0; return s_inbox_len ? &s_inbox[0].tuple : NULL; }
Tuple *dict_read_next(DictionaryIterator *iter) {
  return ++s_read_pos < s_inbox_len ? &s_inbox[s_read_pos].tuple : NULL;
}

// "key=value key=value ..." -> the app's inbox handler
static void deliver(const char *text) {
  if (!s_inbox_handler) {
    if (s_pending_len < 16) snprintf(s_pending[s_pending_len++], sizeof(s_pending[0]), "%s", text);
    return;
  }
  s_inbox_len = 0;
  char buf[512];
  snprintf(buf, sizeof(buf), "%s", text);
  for (char *tok = strtok(buf, " \t\r\n"); tok && s_inbox_len < MAX_TUPLES; tok = strtok(NULL, " \t\r\n")) {
    char *eq = strchr(tok, '=');
    if (!eq) continue;
    set_tuple(&s_inbox[s_inbox_len++], strtoul(tok, NULL, 10), strtol(eq + 1, NULL, 10));
  }
  if (s_inbox_len) s_inbox_handler(&s_iter, s_message_context);
}

// -------------------------------------------------------------- event loop --

static bool s_started;

static void handle_command(char *line) {
  char *arg = strchr(line, ' ');
  if (arg) *arg++ = 0; else arg = "";
  if (!strcmp(line, "battery")) {
    int pct = 80, charging = 0, plugged = 0;
    sscanf(arg, "%d %d %d", &pct, &charging, &plugged);
    s_battery = (BatteryChargeState){ .charge_percent = pct, .is_charging = charging, .is_plugged = plugged };
    if (s_started && s_battery_handler) s_battery_handler(s_battery);
  } else if (!strcmp(line, "connected")) {
    s_connected = atoi(arg);
    if (s_started) {
      if (s_conn_handlers.pebble_app_connection_handler) s_conn_handlers.pebble_app_connection_handler(s_connected);
      if (s_conn_handlers.pebblekit_connection_handler) s_conn_handlers.pebblekit_connection_handler(s_connected);
    }
  } else if (!strcmp(line, "quiet")) {
    s_quiet = atoi(arg);
  } else if (!strcmp(line, "24h")) {
    s_24h = atoi(arg);
    if (s_started) check_tick(true);
  } else if (!strcmp(line, "steps")) {
    s_steps = atoi(arg);
  } else if (!strcmp(line, "obstruct")) {
    s_obstruct = atoi(arg) ? H * 51 / 168 : 0;   // Quick View covers about 30% of the screen
    if (s_started) {
      if (s_area_handlers.will_change) s_area_handlers.will_change(GRect(0, 0, W, H - s_obstruct), s_area_context);
      if (s_area_handlers.change) s_area_handlers.change(ANIMATION_NORMALIZED_MAX, s_area_context);
      if (s_area_handlers.did_change) s_area_handlers.did_change(s_area_context);
    }
    s_dirty = true;
  } else if (!strcmp(line, "offset")) {
    s_time_offset = atol(arg);
  } else if (!strcmp(line, "tick")) {
    if (s_started) check_tick(true);
  } else if (!strcmp(line, "msg")) {
    deliver(arg);
  } else if (!strcmp(line, "go")) {
    s_started = true;
  }
}

// Reads whatever is waiting on stdin. Returns false once the server has gone away.
static bool read_commands(int timeout_ms) {
  static char buf[4096];
  static int len;
  struct pollfd fd = { .fd = 0, .events = POLLIN };
  int ready = poll(&fd, 1, timeout_ms);
  if (ready <= 0) return true;
  int n = read(0, buf + len, sizeof(buf) - 1 - len);
  if (n <= 0) return false;
  len += n;
  buf[len] = 0;
  char *start = buf, *nl;
  while ((nl = strchr(start, '\n'))) {
    *nl = 0;
    handle_command(start);
    start = nl + 1;
  }
  len = strlen(start);
  memmove(buf, start, len + 1);
  if (len >= (int)sizeof(buf) - 1) len = 0;
  return true;
}

void app_event_loop(void) {
  for (;;) {
    while (s_pending_len && s_inbox_handler) {
      char text[512];
      memcpy(text, s_pending[0], sizeof(text));
      memmove(s_pending[0], s_pending[1], sizeof(s_pending[0]) * --s_pending_len);
      deliver(text);
    }

    int64_t now = mono_ms();
    for (int i = 0; i < MAX_TIMERS; i++) {
      if (s_timers[i].live && s_timers[i].due <= now) {
        s_timers[i].live = false;
        s_timers[i].cb(s_timers[i].data);
      }
    }
    check_tick(false);
    if (s_dirty) render();

    // sleep until the next timer, the next second, or a command
    time_t sec; int ms;
    real_now(&sec, &ms);
    int64_t wait = 1000 - ms + 1;
    now = mono_ms();
    for (int i = 0; i < MAX_TIMERS; i++) {
      if (s_timers[i].live && s_timers[i].due - now < wait) wait = s_timers[i].due - now;
    }
    if (wait < 0) wait = 0;
    if (!read_commands((int)wait)) return;
  }
}

int main(void) {
  // Settings sent before "go" are in place before the watchface starts, as they would be on
  // a watch that already had them saved.
  while (!s_started) {
    if (!read_commands(-1)) return 0;
  }
  app_main();
  return 0;
}
