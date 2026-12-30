// Flight Radar: live ADS-B traffic around you on a Wingbits-style dark map.
// Watch side: receives map geometry + aircraft from the phone and draws them.
#include <pebble.h>

// ---------- layout ----------
#if defined(PBL_ROUND)
// Round 2: 260 x 260. Battery, time and a fitness/date row on top, readout at the bottom.
#define TOP_H 56
#define BOT_H 62
#define MAP_R 68   // px from the map center to the bands: the range ring
#else
// Time 2: 200 x 228.
#define TOP_H 30
#define TIME_Y (-1)   // FONT_TIME_22 box top that centers the digits in the top bar
#define BOT_H 34
#define MAP_R 77
#endif
#define MAX_PLANES 60
#define PLANE_BYTES 24
#define TRAIL_MAX 1700
#define LIVE_FETCH_S 6   // refetch spacing while live: stays under Wingbits' 12 requests a minute
#define CMD_REFRESH 1
#define CMD_HELLO 2
#define CMD_ZOOM 3

// Map record types (must match pkjs/geo.js)
#define REC_WATER 1
#define REC_HOLE 2
#define REC_HIGHWAY 3
#define REC_MAJOR 4
#define REC_RUNWAY 5
#define REC_MINOR 6
#define REC_TAXIWAY 7

// Persist keys
#define P_ROADS 1
#define P_RING 2
#define P_INTERVAL 3
#define P_RADIUS 4
#define P_TOUCH_ZOOM 5
#define P_LIVE 6
#define P_NIGHT_FROM 7
#define P_NIGHT_TO 8
#define P_LABELS 9
#define P_BATTERY 10
#define P_HR 11
#define P_STEPS 12
#define P_RANGE_LABEL 13
#define P_LIGHT 14

typedef struct {
  int16_t x, y;      // 4 m units from map anchor, y north
  int16_t alt;       // 25 ft units, INT16_MIN = unknown
  uint8_t hdg;       // 256 = full circle
  uint8_t flags;     // bit0 heading valid, bit1 on ground
  uint8_t cat;
  uint16_t gs;       // knots
  char cs[9];
  char type[5];      // ICAO type like B738, may be empty
} Plane;

static Window *s_window;
static Layer *s_canvas;
static GFont s_font_time, s_font_time_s, s_font_small, s_font_tiny;

// Map currently shown, plus one being received.
static uint8_t *s_map;
static uint32_t s_map_len;
static int32_t s_map_id = -1;
static int32_t s_mpp10 = 2405; // meters per pixel x10 (10 nm default)
static uint8_t *s_pending;
static uint32_t s_pending_total, s_pending_got;
static int32_t s_pending_id = -1, s_pending_mpp10;

static Plane s_planes[MAX_PLANES];
static int s_plane_count;
static time_t s_planes_time;
static int32_t s_user_x, s_user_y;
static int32_t s_unit = 4, s_pending_unit = 4;  // meters per coordinate step (grows at wide ranges)
static char s_src[20];
static char s_status[20];
static char s_loc_label[16];  // set when the map is centered on a fixed place
static char s_route[12];      // "SJC-LAS" for the nearest plane
static char s_route_cs[9];    // which callsign the route belongs to
static char s_alert[20];
static time_t s_alert_until;
static int s_alert_kind;
static uint8_t s_trails[TRAIL_MAX];
static uint16_t s_trails_len;

static int s_road_style = 1;  // 0 solid, 1 dithered, 2 hidden
static int s_show_ring = 0;
static int s_interval = 60;  // background refresh, minutes (0 = off)
static int s_radius_nm = 10;
static int s_touch_zoom = 1;  // 0 off, 1 swipe up = in, 2 down = in, 3 right = in, 4 left = in
static int s_live_secs = 10;  // live window after a wrist flick
static time_t s_live_until, s_live_next;
static int s_night_from = -1, s_night_to = -1;  // overnight pause hours, -1 = off
static int s_labels = 0, s_battery = 1, s_show_hr = 1, s_show_steps = 1, s_range_label = 0;
static const int RANGES[] = { 1, 2, 3, 5, 7, 10, 15, 20, 30, 40, 60, 80, 100 };
static AppTimer *s_zoom_timer;
static int s_minutes;
static time_t s_last_request;
static bool s_connected = true;

static GPath *s_jet, *s_heavy, *s_light, *s_other;

// Tap-to-select: the chosen plane is tracked by callsign across refreshes.
#define SHOW_UNDERSCORE 0
// PebbleOS does not deliver touch input to watchfaces yet; tap/swipe code stays for a companion app.
#define WATCHFACE_TOUCH 0
#define SELECT_TIMEOUT_S 120
static char s_sel_cs[9];
static time_t s_sel_time;
static GPoint s_touch_start, s_touch_last;
static AppTimer *s_light_timer;
static int s_light_secs = 10;  // backlight hold after a wrist flick; 0 = leave it to the system
static void light_hold(void);
static bool s_touch_moved;

// ---------- aircraft silhouettes (our own, pointing north) ----------
static GPoint JET_PTS[] = {
  {0, -8}, {2, -6}, {2, -2}, {7, 2}, {7, 4}, {2, 2}, {2, 5}, {4, 7}, {4, 8}, {0, 7},
  {-4, 8}, {-4, 7}, {-2, 5}, {-2, 2}, {-7, 4}, {-7, 2}, {-2, -2}, {-2, -6}
};
static GPoint HEAVY_PTS[] = {
  {0, -10}, {2, -8}, {2, -3}, {9, 2}, {9, 5}, {2, 3}, {2, 6}, {5, 9}, {5, 10}, {0, 9},
  {-5, 10}, {-5, 9}, {-2, 6}, {-2, 3}, {-9, 5}, {-9, 2}, {-2, -3}, {-2, -8}
};
static GPoint LIGHT_PTS[] = {
  {0, -6}, {1, -5}, {1, -3}, {6, -3}, {6, -1}, {1, -1}, {1, 3}, {3, 4}, {3, 5}, {-3, 5},
  {-3, 4}, {-1, 3}, {-1, -1}, {-6, -1}, {-6, -3}, {-1, -3}, {-1, -5}
};
static GPoint OTHER_PTS[] = { {0, -4}, {4, 0}, {0, 4}, {-4, 0} };
// Small icons for wide ranges, where 60 full-size icons would pile up. Rotating a tiny GPath
// breaks thin wings apart, so these are pre-drawn pixel frames, one per 22.5 degrees of heading.
// Generated by tools/icons2.py: [heading/22.5][row], bit x = column x, 11x11 centered on (5,5).
static const uint16_t JET_S_BITS[16][11] = {
  {0x020, 0x070, 0x070, 0x070, 0x070, 0x1fc, 0x3fe, 0x777, 0x070, 0x070, 0x0f8},
  {0x080, 0x0c0, 0x0c0, 0x060, 0x07e, 0x0ff, 0x0f0, 0x1f0, 0x398, 0x21e, 0x030},
  {0x000, 0x200, 0x300, 0x380, 0x1c3, 0x1fe, 0x0fc, 0x078, 0x0dd, 0x186, 0x104},
  {0x000, 0x006, 0x00c, 0x73c, 0x3f8, 0x0f9, 0x07f, 0x066, 0x062, 0x062, 0x020},
  {0x008, 0x018, 0x038, 0x031, 0x3ff, 0x7ff, 0x3ff, 0x031, 0x038, 0x018, 0x008},
  {0x020, 0x062, 0x062, 0x066, 0x07f, 0x0f9, 0x3f8, 0x73c, 0x00c, 0x006, 0x000},
  {0x044, 0x062, 0x037, 0x03c, 0x03c, 0x038, 0x07c, 0x0f6, 0x1e3, 0x380, 0x000},
  {0x030, 0x21e, 0x398, 0x1f0, 0x0f0, 0x0ff, 0x07e, 0x060, 0x0c0, 0x0c0, 0x080},
  {0x0f8, 0x070, 0x070, 0x777, 0x3fe, 0x1fc, 0x070, 0x070, 0x070, 0x070, 0x020},
  {0x060, 0x3c2, 0x0ce, 0x07c, 0x078, 0x7f8, 0x3f0, 0x030, 0x018, 0x018, 0x008},
  {0x104, 0x30c, 0x5d8, 0x0f0, 0x1f8, 0x3fc, 0x61c, 0x00e, 0x006, 0x002, 0x000},
  {0x020, 0x230, 0x230, 0x330, 0x7f0, 0x4f8, 0x0fe, 0x1e7, 0x180, 0x300, 0x000},
  {0x080, 0x0c0, 0x0e0, 0x460, 0x7fe, 0x7ff, 0x7fe, 0x460, 0x0e0, 0x0c0, 0x080},
  {0x000, 0x300, 0x180, 0x1e7, 0x0fe, 0x4f8, 0x7f0, 0x330, 0x230, 0x230, 0x020},
  {0x000, 0x00e, 0x63c, 0x378, 0x1f0, 0x0e0, 0x1e0, 0x1e0, 0x760, 0x230, 0x110},
  {0x008, 0x018, 0x018, 0x030, 0x3f0, 0x7f8, 0x078, 0x07c, 0x0ce, 0x3c2, 0x060},
};
// Quiet Time: muted speaker, 12x12. From TimeStyle by Freakified (status-dnd.png), MIT license:
// https://github.com/freakified/TimeStylePebble (see THIRD_PARTY.md).
static const uint16_t QUIET_BITS[12] = { 0x000, 0x0c4, 0x0e8, 0x0f0, 0x0ee, 0x0de, 0x0be, 0x17e, 0x2f0, 0x4e0, 0x0c0, 0x000 };
// Heart (9x9) and shoe (12x8) outlines, scaled down from TimeStyle's HEALTH_HEART / HEALTH_STEPS
// (Freakified, MIT; see THIRD_PARTY.md).
static const uint16_t HEART_BITS[9] = { 0x044, 0x0aa, 0x111, 0x101, 0x101, 0x082, 0x044, 0x028, 0x010 };
static const uint16_t SHOE_BITS[8] = { 0x018, 0x067, 0x061, 0x1d1, 0x301, 0xdff, 0x881, 0xfff };
// Wingbits mark (16x10), scaled from the white logo in the Wingbits brand kit (wingbits.com/brand-kit).
static const uint16_t WB_BITS[10] = { 0xe01f, 0x9021, 0x9841, 0x8882, 0x8d84, 0x850c, 0x8408, 0x8210, 0x8a20, 0xf9e0 };
// Battery digits: IBM Plex Mono SemiBold 11 px, rasterized (OFL). [digit][row], bit x = column x.
#define BATT_DIGIT_H 8
static const uint8_t BATT_DIGIT_W[10] = { 6, 5, 5, 5, 6, 5, 6, 5, 6, 6 };
static const uint8_t BATT_DIGITS[10][8] = {
  { 0x1c, 0x32, 0x23, 0x23, 0x2b, 0x2b, 0x32, 0x1c },
  { 0x0e, 0x0f, 0x0d, 0x0c, 0x0c, 0x0c, 0x0c, 0x1f },
  { 0x0f, 0x19, 0x18, 0x18, 0x0c, 0x06, 0x03, 0x1f },
  { 0x0f, 0x19, 0x18, 0x0e, 0x18, 0x18, 0x19, 0x0f },
  { 0x18, 0x1c, 0x14, 0x16, 0x13, 0x3f, 0x10, 0x10 },
  { 0x1f, 0x01, 0x01, 0x0f, 0x19, 0x10, 0x19, 0x0f },
  { 0x18, 0x0c, 0x06, 0x1e, 0x33, 0x22, 0x32, 0x1c },
  { 0x1f, 0x19, 0x19, 0x08, 0x0c, 0x04, 0x06, 0x06 },
  { 0x1e, 0x32, 0x32, 0x1c, 0x32, 0x23, 0x32, 0x1e },
  { 0x1c, 0x32, 0x23, 0x32, 0x3e, 0x30, 0x18, 0x0c },
};


static const GPathInfo JET_INFO = { ARRAY_LENGTH(JET_PTS), JET_PTS };
static const GPathInfo HEAVY_INFO = { ARRAY_LENGTH(HEAVY_PTS), HEAVY_PTS };
static const GPathInfo LIGHT_INFO = { ARRAY_LENGTH(LIGHT_PTS), LIGHT_PTS };
static const GPathInfo OTHER_INFO = { ARRAY_LENGTH(OTHER_PTS), OTHER_PTS };

// Draws pixel rows (bit x = column x) with the top-left at o, in the current stroke color.
static void draw_bits(GContext *ctx, const uint16_t *rows, int n, GPoint o) {
  for (int y = 0; y < n; y++) {
    uint16_t r = rows[y];
    for (int x = 0; r; x++, r >>= 1) {
      if (r & 1) { graphics_draw_pixel(ctx, GPoint(o.x + x, o.y + y)); }
    }
  }
}

// ---------- helpers ----------
static int map_cx(GRect b) { return b.size.w / 2; }
static int map_cy(GRect b) { return (TOP_H + (b.size.h - BOT_H)) / 2; }

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static int32_t isqrt(int32_t v) {
  if (v <= 0) { return 0; }
  int32_t r = v, last;
  do { last = r; r = (r + v / r) / 2; } while (r < last);
  return last;
}

// Round an RGB color to the nearest of Pebble's 64 colors.
static GColor snap(int r, int g, int b) {
  GColor8 c;
  c.argb = (uint8_t)((3 << 6) | (((r * 3 + 127) / 255) << 4) | (((g * 3 + 127) / 255) << 2) | ((b * 3 + 127) / 255));
  return c;
}

// Wingbits "thermal" altitude ramp, interpolated, then snapped to the Pebble palette.
static const int32_t ALT_STOPS[7] = { 0, 5000, 10000, 18000, 28000, 36000, 45000 };
static const uint8_t ALT_RGB[7][3] = {
  {0, 217, 255}, {50, 250, 160}, {200, 230, 60}, {255, 180, 35},
  {255, 113, 33}, {245, 70, 45}, {210, 40, 70}
};
static GColor alt_color(int16_t alt25) {
  if (alt25 == INT16_MIN) { return GColorLightGray; }
  int32_t ft = (int32_t)alt25 * 25;
  if (ft <= 0) { return snap(ALT_RGB[0][0], ALT_RGB[0][1], ALT_RGB[0][2]); }
  if (ft >= ALT_STOPS[6]) { return snap(ALT_RGB[6][0], ALT_RGB[6][1], ALT_RGB[6][2]); }
  int i = 0;
  while (i < 5 && ft > ALT_STOPS[i + 1]) { i++; }
  int32_t span = ALT_STOPS[i + 1] - ALT_STOPS[i], t = ft - ALT_STOPS[i];
  int c[3];
  for (int k = 0; k < 3; k++) {
    c[k] = ALT_RGB[i][k] + (int)(((int32_t)ALT_RGB[i + 1][k] - ALT_RGB[i][k]) * t / span);
  }
  return snap(c[0], c[1], c[2]);
}

// World (4 m units) to screen.
static GPoint to_screen(GRect b, int32_t x, int32_t y) {
  int32_t sx = map_cx(b) + ((x - s_user_x) * s_unit * 10) / s_mpp10;
  int32_t sy = map_cy(b) - ((y - s_user_y) * s_unit * 10) / s_mpp10;
  if (sx < -2000) { sx = -2000; } else if (sx > 2000) { sx = 2000; }
  if (sy < -2000) { sy = -2000; } else if (sy > 2000) { sy = 2000; }
  return GPoint((int16_t)sx, (int16_t)sy);
}

// Every-other-pixel line: averages to about #2A2A2A on the black land.
static void draw_dither_line(GContext *ctx, GPoint a, GPoint c, GRect bounds) {
  int dx = abs(c.x - a.x), dy = -abs(c.y - a.y);
  int sx = a.x < c.x ? 1 : -1, sy = a.y < c.y ? 1 : -1;
  int err = dx + dy, x = a.x, y = a.y, guard = 0;
  while (guard++ < 2000) {
    if (((x + y) & 1) == 0 && x >= 0 && y >= 0 && x < bounds.size.w && y < bounds.size.h) {
      graphics_draw_pixel(ctx, GPoint(x, y));
    }
    if (x == c.x && y == c.y) { break; }
    int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x += sx; }
    if (e2 <= dx) { err += dx; y += sy; }
  }
}

static bool seg_visible(GPoint a, GPoint c, GRect b) {
  if (a.x < 0 && c.x < 0) { return false; }
  if (a.y < 0 && c.y < 0) { return false; }
  if (a.x >= b.size.w && c.x >= b.size.w) { return false; }
  if (a.y >= b.size.h && c.y >= b.size.h) { return false; }
  return true;
}

// ---------- drawing ----------
static void draw_map(GContext *ctx, GRect b) {
  if (!s_map || !s_map_len) { return; }
  graphics_context_set_antialiased(ctx, false);
  uint32_t o = 0;
  while (o + 3 <= s_map_len) {
    uint8_t type = s_map[o];
    uint16_t n = rd16(s_map + o + 1);
    const uint8_t *pts = s_map + o + 3;
    o += 3 + (uint32_t)n * 4;
    if (o > s_map_len || n < 2) { break; }

    if (type == REC_WATER || type == REC_HOLE) {
      if (n < 3) { continue; }
      GPoint *buf = malloc(sizeof(GPoint) * n);
      if (!buf) { continue; }
      for (uint16_t i = 0; i < n; i++) {
        buf[i] = to_screen(b, (int16_t)rd16(pts + i * 4), (int16_t)rd16(pts + i * 4 + 2));
      }
      GPath path = { .num_points = n, .points = buf, .rotation = 0, .offset = GPointZero };
      graphics_context_set_fill_color(ctx, type == REC_WATER ? GColorMidnightGreen : GColorBlack);
      gpath_draw_filled(ctx, &path);
      free(buf);
      continue;
    }

    bool runway = type == REC_RUNWAY, taxiway = type == REC_TAXIWAY;
    bool road = !runway && !taxiway;
    if (road && s_road_style == 2) { continue; }
    graphics_context_set_stroke_color(ctx, runway ? GColorLightGray : GColorDarkGray);
    graphics_context_set_stroke_width(ctx, runway ? 2 : 1);
    GPoint prev = to_screen(b, (int16_t)rd16(pts), (int16_t)rd16(pts + 2));
    for (uint16_t i = 1; i < n; i++) {
      GPoint cur = to_screen(b, (int16_t)rd16(pts + i * 4), (int16_t)rd16(pts + i * 4 + 2));
      if (seg_visible(prev, cur, b)) {
        if (road && s_road_style == 1) { draw_dither_line(ctx, prev, cur, b); }
        else { graphics_draw_line(ctx, prev, cur); }
      }
      prev = cur;
    }
  }
  graphics_context_set_stroke_width(ctx, 1);
}

static void draw_ring(GContext *ctx, GRect b) {
  int32_t r = (int32_t)s_radius_nm * 18520 / s_mpp10;
  GPoint c = GPoint(map_cx(b), map_cy(b));
  graphics_context_set_stroke_color(ctx, GColorDarkGray);
  for (int i = 0; s_show_ring && i < 120; i++) {
    int32_t a = TRIG_MAX_ANGLE * i / 120;
    GPoint p = GPoint(c.x + (int16_t)(sin_lookup(a) * r / TRIG_MAX_RATIO),
                      c.y - (int16_t)(cos_lookup(a) * r / TRIG_MAX_RATIO));
    graphics_draw_pixel(ctx, p);
  }
  if (!s_range_label) { return; }
  static char label[8];
  snprintf(label, sizeof(label), "%dNM", s_radius_nm);
  int32_t a = TRIG_MAX_ANGLE / 8; // label at the 1:30 position
  GPoint lp = GPoint(c.x + (int16_t)(sin_lookup(a) * r / TRIG_MAX_RATIO) + 2,
                     c.y - (int16_t)(cos_lookup(a) * r / TRIG_MAX_RATIO) - 12);
  graphics_context_set_text_color(ctx, GColorDarkGray);
  graphics_draw_text(ctx, label, s_font_tiny, GRect(lp.x, lp.y, 40, 14),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
}

// World position (4 m units) of a plane, dead-reckoned forward since the last update (max 3 min).
static void plane_world(const Plane *p, int32_t age, int32_t *ox, int32_t *oy) {
  int32_t x = p->x, y = p->y;
  if ((p->flags & 1) && !(p->flags & 2) && p->gs > 0) {
    if (age > 180) { age = 180; }
    int32_t dist4 = (int32_t)p->gs * 1852 / 3600 * age / s_unit; // coordinate steps
    int32_t ang = TRIG_MAX_ANGLE * p->hdg / 256;
    x += sin_lookup(ang) * dist4 / TRIG_MAX_RATIO;
    y += cos_lookup(ang) * dist4 / TRIG_MAX_RATIO;
  }
  *ox = x; *oy = y;
}

static GPoint plane_pos(GRect b, const Plane *p, int32_t age) {
  int32_t x, y;
  plane_world(p, age, &x, &y);
  return to_screen(b, x, y);
}

// Index of the plane shown in the bottom band: the tapped one if still present, else the nearest.
static int selected_index(void) {
  if (!s_sel_cs[0]) { return 0; }
  for (int i = 0; i < s_plane_count; i++) {
    if (strncmp(s_planes[i].cs, s_sel_cs, 8) == 0) { return i; }
  }
  s_sel_cs[0] = 0;
  return 0;
}

static void draw_heli(GContext *ctx, GPoint c, int32_t ang, GColor color) {
  graphics_context_set_fill_color(ctx, color);
  graphics_context_set_stroke_color(ctx, color);
  graphics_fill_circle(ctx, c, 2);
  for (int k = 0; k < 2; k++) {
    int32_t a = ang + TRIG_MAX_ANGLE / 8 + k * TRIG_MAX_ANGLE / 4;
    int16_t dx = (int16_t)(sin_lookup(a) * 6 / TRIG_MAX_RATIO), dy = (int16_t)(cos_lookup(a) * 6 / TRIG_MAX_RATIO);
    graphics_draw_line(ctx, GPoint(c.x - dx, c.y + dy), GPoint(c.x + dx, c.y - dy));
  }
  int16_t tx = (int16_t)(sin_lookup(ang) * 6 / TRIG_MAX_RATIO), ty = (int16_t)(cos_lookup(ang) * 6 / TRIG_MAX_RATIO);
  graphics_draw_line(ctx, c, GPoint(c.x - tx, c.y + ty));
}

// Dotted line in a color: trails read as lighter than the planes themselves.
static void draw_dotted(GContext *ctx, GPoint a, GPoint c, GRect b) {
  if (seg_visible(a, c, b)) { draw_dither_line(ctx, a, c, b); }
}

// Trails from the phone: [plane index][count][count x (x, y)], joined to each plane's live position.
static void draw_trails(GContext *ctx, GRect b) {
  int32_t age = (int32_t)(time(NULL) - s_planes_time);
  uint16_t o = 0;
  graphics_context_set_antialiased(ctx, false);
  while (o + 2 <= s_trails_len) {
    uint8_t idx = s_trails[o], n = s_trails[o + 1];
    const uint8_t *pts = s_trails + o + 2;
    o += 2 + n * 4;
    if (o > s_trails_len || idx >= s_plane_count || n == 0) { break; }
    graphics_context_set_stroke_color(ctx, alt_color(s_planes[idx].alt));
    GPoint prev = to_screen(b, (int16_t)rd16(pts), (int16_t)rd16(pts + 2));
    for (uint8_t i = 1; i < n; i++) {
      GPoint cur = to_screen(b, (int16_t)rd16(pts + i * 4), (int16_t)rd16(pts + i * 4 + 2));
      draw_dotted(ctx, prev, cur, b);
      prev = cur;
    }
    draw_dotted(ctx, prev, plane_pos(b, &s_planes[idx], age), b);
  }
}

static int text_w(const char *t, GFont f);

static bool boxes_overlap(GRect a, GRect b) {
  return a.origin.x < b.origin.x + b.size.w && b.origin.x < a.origin.x + a.size.w &&
         a.origin.y < b.origin.y + b.size.h && b.origin.y < a.origin.y + a.size.h;
}

// Callsign labels (5 nm and closer), drawn after every plane and the brackets. A label sits to the
// upper right of its plane (the selected plane's goes outside its brackets), flips to the left if it
// would run into the brackets, the corner status, the range label, another label or the screen
// edge, and is skipped if both sides collide. The selected plane is labelled first.
#define LABEL_AVOID 24
static void draw_labels(GContext *ctx, GRect b, int32_t age, int sel, int br) {
  GRect avoid[LABEL_AVOID];
  int n = 0;
  if (sel >= 0) {
    GPoint sc = plane_pos(b, &s_planes[sel], age);
    avoid[n++] = GRect(sc.x - br - 1, sc.y - br - 1, 2 * br + 3, 2 * br + 3);
  }
  avoid[n++] = GRect(b.size.w - 56, TOP_H, 56, 16);  // source + plane count corner
  if (s_range_label) {
    int32_t r = (int32_t)s_radius_nm * 18520 / s_mpp10;
    int32_t a = TRIG_MAX_ANGLE / 8;
    avoid[n++] = GRect(map_cx(b) + (int16_t)(sin_lookup(a) * r / TRIG_MAX_RATIO) + 2,
                       map_cy(b) - (int16_t)(cos_lookup(a) * r / TRIG_MAX_RATIO) - 9, 30, 10);
  }
  graphics_context_set_text_color(ctx, GColorLightGray);
  for (int o = -1; o < s_plane_count; o++) {
    int i = (o < 0) ? sel : o;           // selected plane first, then nearest outward
    if (i < 0 || (o >= 0 && i == sel)) { continue; }
    const Plane *p = &s_planes[i];
    if (!p->cs[0]) { continue; }
    GPoint c = plane_pos(b, p, age);
    if (c.x < 0 || c.y < TOP_H || c.x > b.size.w || c.y > b.size.h - BOT_H) { continue; }
    int tw = text_w(p->cs, s_font_tiny);
    int off = (i == sel) ? br + 3 : 10;          // clear of the plane (and its brackets)
    int up = (i == sel) ? br + 8 : 14;
    GRect right = GRect(c.x + off, c.y - up, tw, 14), left = GRect(c.x - off - tw, c.y - up, tw, 14);
    GRect *pick = NULL;
    for (int side = 0; side < 2 && !pick; side++) {
      GRect *cand = side ? &left : &right;
      // glyphs fill roughly rows +3..+11 of the 14 px text box
      GRect ink = GRect(cand->origin.x, cand->origin.y + 3, cand->size.w, 9);
      bool hit = ink.origin.y < TOP_H || ink.origin.y + ink.size.h > b.size.h - BOT_H ||
                 ink.origin.x < 1 || ink.origin.x + ink.size.w > b.size.w - 1;
      for (int k = 0; k < n && !hit; k++) {
        if (k == 0 && sel >= 0 && i == sel) { continue; }  // its own brackets are already cleared
        hit = boxes_overlap(ink, avoid[k]);
      }
      if (!hit) { pick = cand; }
    }
    if (pick) {
      graphics_draw_text(ctx, p->cs, s_font_tiny, GRect(pick->origin.x, pick->origin.y, tw + 4, 14),
                         GTextOverflowModeFill, GTextAlignmentLeft, NULL);
      if (n < LABEL_AVOID) { avoid[n++] = GRect(pick->origin.x - 2, pick->origin.y + 2, pick->size.w + 4, 11); }
    }
  }
}

static void draw_planes(GContext *ctx, GRect b) {
  int32_t age = (int32_t)(time(NULL) - s_planes_time);
  int sel = selected_index();
  bool small = s_mpp10 > 9000;  // wider than ~40 nm
  graphics_context_set_antialiased(ctx, false);
  for (int i = s_plane_count - 1; i >= 0; i--) {
    const Plane *p = &s_planes[i];
    GPoint c = plane_pos(b, p, age);
    if (c.x < -12 || c.y < TOP_H - 12 || c.x > b.size.w + 12 || c.y > b.size.h - BOT_H + 12) { continue; }
    GColor color = alt_color(p->alt);
    int32_t ang = (p->flags & 1) ? TRIG_MAX_ANGLE * p->hdg / 256 : 0;
    bool light = p->cat == 1 || p->cat == 9 || p->cat == 12;
    bool other = p->cat == 10 || p->cat == 11 || p->cat == 14;
    if (p->cat == 7) {
      draw_heli(ctx, c, ang, color);
    } else if (small && !other) {
      graphics_context_set_stroke_color(ctx, color);
      draw_bits(ctx, JET_S_BITS[(((p->flags & 1) ? p->hdg : 0) * 16 + 128) / 256 % 16], 11, GPoint(c.x - 5, c.y - 5));
    } else {
      GPath *path = s_jet;
      if (p->cat == 5) { path = s_heavy; }
      else if (light) { path = s_light; }
      if (other) { path = s_other; }
      gpath_rotate_to(path, ang);
      gpath_move_to(path, c);
      graphics_context_set_fill_color(ctx, color);
      graphics_context_set_stroke_color(ctx, color);
      gpath_draw_filled(ctx, path);
      gpath_draw_outline(ctx, path); // keeps thin wings solid after rotation
    }
    if (i == sel) {
      // Target brackets: white on the nearest aircraft, orange on one you tapped.
      graphics_context_set_stroke_color(ctx, s_sel_cs[0] ? GColorOrange : GColorWhite);
      const int r = small ? 8 : 11, l = 3;
      for (int sx = -1; sx <= 1; sx += 2) {
        for (int sy = -1; sy <= 1; sy += 2) {
          GPoint k = GPoint(c.x + sx * r, c.y + sy * r);
          graphics_draw_line(ctx, k, GPoint(k.x - sx * l, k.y));
          graphics_draw_line(ctx, k, GPoint(k.x, k.y - sy * l));
        }
      }
    }
  }
  if (s_labels && s_radius_nm <= 5) { draw_labels(ctx, b, age, sel, small ? 8 : 11); }
}

static void draw_user(GContext *ctx, GRect b) {
  GPoint c = GPoint(map_cx(b), map_cy(b));
  graphics_context_set_stroke_color(ctx, GColorOrange);
  if (s_loc_label[0]) {
    graphics_context_set_antialiased(ctx, false);
    graphics_draw_line(ctx, GPoint(c.x - 7, c.y), GPoint(c.x - 3, c.y));
    graphics_draw_line(ctx, GPoint(c.x + 3, c.y), GPoint(c.x + 7, c.y));
    graphics_draw_line(ctx, GPoint(c.x, c.y - 7), GPoint(c.x, c.y - 3));
    graphics_draw_line(ctx, GPoint(c.x, c.y + 3), GPoint(c.x, c.y + 7));
    return;
  }
  graphics_context_set_antialiased(ctx, true);
  graphics_context_set_fill_color(ctx, GColorOrange);
  graphics_fill_circle(ctx, c, 3);
  graphics_draw_circle(ctx, c, 6);
}

// ---------- bands ----------
static void time_text(char *out, size_t n) {
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  static char tbuf[8];
  strftime(tbuf, sizeof(tbuf), clock_is_24h_style() ? "%H:%M" : "%I:%M", t);
  char *tstr = (!clock_is_24h_style() && tbuf[0] == '0') ? tbuf + 1 : tbuf;
  snprintf(out, n, "%s%s", SHOW_UNDERSCORE ? "_" : "", tstr);
}

// "MON 23"
static void date_text(char *out, size_t n) {
  time_t now = time(NULL);
  char date[12];
  strftime(date, sizeof(date), "%a %d", localtime(&now));
  for (char *q = date; *q; q++) { if (*q >= 'a' && *q <= 'z') { *q -= 32; } }
  snprintf(out, n, "%s", date);
}


static void format_alt(char *out, size_t n, int16_t alt25) {
  if (alt25 == INT16_MIN) { snprintf(out, n, "ALT ?"); return; }
  int32_t ft = (int32_t)alt25 * 25;
  if (ft >= 18000) { snprintf(out, n, "FL%03d", (int)((ft + 50) / 100)); }
  else if (ft >= 1000) { snprintf(out, n, "%d,%03dFT", (int)(ft / 1000), (int)(ft % 1000)); }
  else { snprintf(out, n, "%dFT", (int)(ft < 0 ? 0 : ft)); }
}

static const char *cat_name(uint8_t cat) {
  switch (cat) {
    case 1: return "LIGHT";
    case 2: return "SMALL";
    case 3: return "LARGE";
    case 4: return "B757";
    case 5: return "HEAVY";
    case 6: return "FAST";
    case 7: return "HELI";
    case 9: return "GLIDER";
    case 10: return "BALLOON";
    case 12: return "ULTRALT";
    case 14: return "UAV";
    default: return "";
  }
}

static int text_w(const char *txt, GFont font) {
  return graphics_text_layout_get_content_size(txt, font, GRect(0, 0, 300, 30),
                                               GTextOverflowModeFill, GTextAlignmentLeft).w;
}

// Arrow pointing from the user toward a direction vector (y north), centered on ac.
// Generated by tools/arrows.py: [direction/22.5 clockwise from north][row], bit x = column x, 13x13 centered on (6,6).
static const uint16_t ARROW_BITS[16][13] = {
  {0x0060, 0x00f0, 0x00f0, 0x01f8, 0x03fc, 0x0060, 0x0060, 0x0060, 0x0060, 0x0060, 0x0060, 0x0060, 0x0000},
  {0x0100, 0x0380, 0x07c0, 0x0fe0, 0x01b0, 0x0180, 0x00c0, 0x00c0, 0x0060, 0x0060, 0x0030, 0x0030, 0x0000},
  {0x0000, 0x0000, 0x03f0, 0x03e0, 0x03c0, 0x03e0, 0x0370, 0x0238, 0x001c, 0x000e, 0x0004, 0x0000, 0x0000},
  {0x0000, 0x0200, 0x0600, 0x0e00, 0x1f80, 0x0fe0, 0x0678, 0x031e, 0x0106, 0x0000, 0x0000, 0x0000, 0x0000},
  {0x0000, 0x0000, 0x0100, 0x0300, 0x0f00, 0x1ffe, 0x1ffe, 0x0f00, 0x0300, 0x0100, 0x0000, 0x0000, 0x0000},
  {0x0000, 0x0000, 0x0000, 0x0000, 0x0106, 0x031e, 0x0678, 0x0fe0, 0x1f80, 0x0e00, 0x0600, 0x0200, 0x0000},
  {0x0000, 0x0008, 0x001c, 0x0038, 0x0470, 0x06e0, 0x07c0, 0x0780, 0x07c0, 0x07e0, 0x0000, 0x0000, 0x0000},
  {0x0000, 0x0030, 0x0030, 0x0060, 0x0060, 0x00c0, 0x00c0, 0x0180, 0x01b0, 0x0fe0, 0x07c0, 0x0380, 0x0100},
  {0x0000, 0x00c0, 0x00c0, 0x00c0, 0x00c0, 0x00c0, 0x00c0, 0x00c0, 0x07f8, 0x03f0, 0x01e0, 0x01e0, 0x00c0},
  {0x0000, 0x0180, 0x0180, 0x00c0, 0x00c0, 0x0060, 0x0060, 0x0030, 0x01b0, 0x00fe, 0x007c, 0x0038, 0x0010},
  {0x0000, 0x0000, 0x0400, 0x0e00, 0x0700, 0x0388, 0x01d8, 0x00f8, 0x0078, 0x00f8, 0x01f8, 0x0000, 0x0000},
  {0x0000, 0x0000, 0x0000, 0x0000, 0x0c10, 0x0f18, 0x03cc, 0x00fe, 0x003f, 0x000e, 0x000c, 0x0008, 0x0000},
  {0x0000, 0x0000, 0x0000, 0x0010, 0x0018, 0x001e, 0x0fff, 0x0fff, 0x001e, 0x0018, 0x0010, 0x0000, 0x0000},
  {0x0000, 0x0008, 0x000c, 0x000e, 0x003f, 0x00fe, 0x03cc, 0x0f18, 0x0c10, 0x0000, 0x0000, 0x0000, 0x0000},
  {0x0000, 0x0000, 0x0000, 0x00fc, 0x007c, 0x003c, 0x007c, 0x00ec, 0x01c4, 0x0380, 0x0700, 0x0200, 0x0000},
  {0x0010, 0x0038, 0x007c, 0x00fe, 0x01b0, 0x0030, 0x0060, 0x0060, 0x00c0, 0x00c0, 0x0180, 0x0180, 0x0000},
};

// Bearing arrow centered on ac, pointing along (dxp, dyp) with y north. Pre-drawn frames keep
// diagonal arrows crisp.
static void draw_arrow(GContext *ctx, GPoint ac, int32_t dxp, int32_t dyp, GColor color) {
  while (dxp > 32767 || dxp < -32767 || dyp > 32767 || dyp < -32767) { dxp /= 2; dyp /= 2; }
  int32_t a = (dxp || dyp) ? atan2_lookup((int16_t)dxp, (int16_t)dyp) : 0;  // clockwise from north
  if (a < 0) { a += TRIG_MAX_ANGLE; }
  int k = (int)((a * 16 + TRIG_MAX_ANGLE / 2) / TRIG_MAX_ANGLE) % 16;
  graphics_context_set_stroke_color(ctx, color);
  draw_bits(ctx, ARROW_BITS[k], 13, GPoint(ac.x - 6, ac.y - 6));
}

// Everything the readout shows about the highlighted plane.
typedef struct {
  const Plane *p;
  int32_t dxp, dyp;       // direction toward it (scaled), y north
  char dist[12], alt[16], spd[12];
  const char *route, *kind;
  GColor color;
} Readout;

static bool readout(Readout *r) {
  if (!s_plane_count) { return false; }
  const Plane *p = &s_planes[selected_index()];
  int32_t age = (int32_t)(time(NULL) - s_planes_time);
  int32_t wx, wy;
  plane_world(p, age, &wx, &wy);
  int32_t dxp = wx - s_user_x, dyp = wy - s_user_y, unit = s_unit;
  while (abs(dxp) > 4000 || abs(dyp) > 4000) { dxp /= 2; dyp /= 2; unit *= 2; }
  int32_t tenths = isqrt(dxp * dxp + dyp * dyp) * unit * 10 / 1852;
  r->p = p;
  r->dxp = dxp; r->dyp = dyp;
  snprintf(r->dist, sizeof(r->dist), "%d.%dNM", (int)(tenths / 10), (int)(tenths % 10));
  format_alt(r->alt, sizeof(r->alt), p->alt);
  snprintf(r->spd, sizeof(r->spd), "%dKT", (int)p->gs);
  r->route = (s_route[0] && strncmp(s_route_cs, p->cs, 8) == 0) ? s_route : "";
  r->kind = p->type[0] ? p->type : cat_name(p->cat);
  r->color = alt_color(p->alt);
  return true;
}

// Quiet Time indicator. o = top-left of the 12x12 icon.
static void draw_quiet(GContext *ctx, GPoint o) {
  graphics_context_set_stroke_color(ctx, GColorLightGray);
  draw_bits(ctx, QUIET_BITS, 12, o);
}

// ---------- heart rate and steps ----------
// -1 = hidden (setting off, no sensor, or Health off), 0 = no reading yet.
static int health_hr(void) {
#if defined(PBL_HEALTH)
  if (!s_show_hr) { return -1; }
  time_t now = time(NULL);
  if (!(health_service_metric_accessible(HealthMetricHeartRateBPM, now, now) & HealthServiceAccessibilityMaskAvailable)) { return -1; }
  return (int)health_service_peek_current_value(HealthMetricHeartRateBPM);
#else
  return -1;
#endif
}

static int health_steps(void) {
#if defined(PBL_HEALTH)
  if (!s_show_steps) { return -1; }
  if (!(health_service_metric_accessible(HealthMetricStepCount, time_start_of_today(), time(NULL)) & HealthServiceAccessibilityMaskAvailable)) { return -1; }
  return (int)health_service_sum_today(HealthMetricStepCount);
#else
  return -1;
#endif
}

// "8,432"
static void with_commas(char *out, size_t n, int v) {
  if (v >= 1000) { snprintf(out, n, "%d,%03d", v / 1000, v % 1000); } else { snprintf(out, n, "%d", v); }
}

// Heart + bpm, and shoe + steps, each on a line of tiny text whose box starts at y. Return the width
// (0 when hidden); draw only when draw is true.
static int heart_item(GContext *ctx, int x, int y, bool draw) {
  int hr = health_hr();
  if (hr < 0) { return 0; }
  static char hb[8];
  if (hr > 0) { snprintf(hb, sizeof(hb), "%d", hr); } else { strcpy(hb, "--"); }
  int tw = text_w(hb, s_font_tiny);
  if (draw) {
    graphics_context_set_stroke_color(ctx, GColorLightGray);
    graphics_context_set_text_color(ctx, GColorLightGray);
    draw_bits(ctx, HEART_BITS, 9, GPoint(x, y + 3));
    graphics_draw_text(ctx, hb, s_font_tiny, GRect(x + 11, y, tw + 4, 14), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  }
  return 11 + tw;
}

static int steps_item(GContext *ctx, int x, int y, bool draw) {
  int st = health_steps();
  if (st < 0) { return 0; }
  static char sb[12];
  with_commas(sb, sizeof(sb), st);
  int tw = text_w(sb, s_font_tiny);
  if (draw) {
    graphics_context_set_stroke_color(ctx, GColorLightGray);
    graphics_context_set_text_color(ctx, GColorLightGray);
    draw_bits(ctx, SHOE_BITS, 8, GPoint(x, y + 3));
    graphics_draw_text(ctx, sb, s_font_tiny, GRect(x + 14, y, tw + 4, 14), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  }
  return 14 + tw;
}

// Both on one line (Round 2).
static int health_line(GContext *ctx, int x, int y, bool draw) {
  int hw = heart_item(ctx, x, y, draw);
  int sw = steps_item(ctx, x + (hw ? hw + 6 : 0), y, draw);
  return hw + (hw && sw ? 6 : 0) + sw;
}

// Android-style battery: the charged part is white, the number sits inside and switches between
// black (over the charged part) and white (over the empty part) pixel by pixel. 27x12 at x, y.
static void draw_battery(GContext *ctx, int x, int y) {
  int pct = battery_state_service_peek().charge_percent;
  const int W = 25, H = 12;
  int fill = (23 * pct + 50) / 100;  // charged columns inside
  // Empty part: black inside a light gray outline, so it reads clearly against the white charge
  // on the real screen (dark gray looked too close to white there).
  graphics_context_set_fill_color(ctx, GColorLightGray);
  graphics_fill_rect(ctx, GRect(x, y, W, H), 3, GCornersAll);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, GRect(x + 1, y + 1, W - 2, H - 2), 2, GCornersAll);
  graphics_context_set_fill_color(ctx, GColorWhite);
  if (pct >= 100) { graphics_fill_rect(ctx, GRect(x, y, W, H), 3, GCornersAll); }
  else if (fill > 0) { graphics_fill_rect(ctx, GRect(x, y, 1 + fill, H), fill >= 3 ? 3 : 0, GCornersLeft); }
  graphics_context_set_fill_color(ctx, pct >= 100 ? GColorWhite : GColorLightGray);
  graphics_fill_rect(ctx, GRect(x + W, y + 3, 2, H - 6), 0, GCornerNone);
  char num[4];
  snprintf(num, sizeof(num), "%d", pct > 100 ? 100 : pct);
  int tw = -1;
  for (char *c = num; *c; c++) { tw += BATT_DIGIT_W[*c - '0'] + 1; }
  int ox = x + (W - tw) / 2, oy = y + (H - BATT_DIGIT_H) / 2, edge = pct >= 100 ? x + W : x + fill;
  for (char *c = num; *c; c++) {
    int d = *c - '0';
    for (int r = 0; r < BATT_DIGIT_H; r++) {
      for (int bx = 0; bx < BATT_DIGIT_W[d]; bx++) {
        if (!(BATT_DIGITS[d][r] >> bx & 1)) { continue; }
        int px = ox + bx;
        graphics_context_set_stroke_color(ctx, px <= edge ? GColorBlack : GColorWhite);
        graphics_draw_pixel(ctx, GPoint(px, oy + r));
      }
    }
    ox += BATT_DIGIT_W[d] + 1;
  }
}

// Something to report (no phone link, an alert, a fetch problem), or NULL when all is well.
static const char *warn_text(void) {
  if (!s_connected) { return "NO PHONE"; }
  if (s_alert[0] && time(NULL) < s_alert_until) { return s_alert; }
  if (s_status[0]) { return s_status; }
  if (!s_src[0]) { return "SYNCING"; }
  return NULL;
}

// Short tag for the data source; NULL for Wingbits, which is shown as its logo.
static const char *src_tag(void) {
  if (strcmp(s_src, "WINGBITS") == 0) { return NULL; }
  if (strcmp(s_src, "ADSB.LOL") == 0) { return "LOL"; }
  if (strcmp(s_src, "ADSB.FI") == 0) { return "FI"; }
  if (strcmp(s_src, "RECEIVER") == 0) { return "RX"; }
  return s_src;
}

// Source + plane count on one line ("<Wingbits logo> 23", "LOL 9"), or the warning in orange.
// Tiny text box starts at y. Returns the width; draws only when draw is true.
static int status_item(GContext *ctx, int x, int y, bool draw) {
  const char *warn = warn_text();
  if (warn) {
    int w = text_w(warn, s_font_tiny);
    if (draw) {
      graphics_context_set_text_color(ctx, strcmp(warn, "SYNCING") == 0 ? GColorLightGray : GColorOrange);
      graphics_draw_text(ctx, warn, s_font_tiny, GRect(x, y, w + 4, 14), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
    }
    return w;
  }
  static char buf[24];
  const char *tag = src_tag();
  if (tag) { snprintf(buf, sizeof(buf), "%s %d", tag, s_plane_count); } else { snprintf(buf, sizeof(buf), "%d", s_plane_count); }
  int tw = text_w(buf, s_font_tiny), lw = tag ? 0 : 16 + 3;
  if (draw) {
    if (!tag) {
      graphics_context_set_stroke_color(ctx, GColorWhite);
      draw_bits(ctx, WB_BITS, 10, GPoint(x, y + 2));
    }
    graphics_context_set_text_color(ctx, GColorLightGray);
    graphics_draw_text(ctx, buf, s_font_tiny, GRect(x + lw, y, tw + 4, 14), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  }
  return lw + tw;
}

static void band_backgrounds(GContext *ctx, GRect b) {
  int y0 = b.size.h - BOT_H;
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, GRect(0, 0, b.size.w, TOP_H), 0, GCornerNone);
  graphics_fill_rect(ctx, GRect(0, y0, b.size.w, BOT_H), 0, GCornerNone);
  graphics_context_set_stroke_color(ctx, GColorDarkGray);
  graphics_draw_line(ctx, GPoint(0, TOP_H - 1), GPoint(b.size.w, TOP_H - 1));
  graphics_draw_line(ctx, GPoint(0, y0), GPoint(b.size.w, y0));
}

#if defined(PBL_ROUND)
// Round 2: everything centered so it stays inside the circle.
static void draw_bands(GContext *ctx, GRect b) {
  band_backgrounds(ctx, b);
  int w = b.size.w, y0 = b.size.h - BOT_H;
  static char tline[10], dline[20];
  // Battery alone at the top, the time under it.
  if (s_battery) { draw_battery(ctx, (w - 27) / 2, 3); }
  time_text(tline, sizeof(tline));
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, tline, s_font_time, GRect(0, 8, w, 36), GTextOverflowModeFill, GTextAlignmentCenter, NULL);
  // Quiet Time icon at the upper left of the time.
  if (quiet_time_is_active()) { draw_quiet(ctx, GPoint((w - text_w(tline, s_font_time)) / 2 - 14, 14)); }
  // Last row: heart rate and steps, then the date, with equal black space left, between and right
  // across the width of the circle at this height (x 34..226).
  date_text(dline, sizeof(dline));
  int hw = health_line(ctx, 0, 0, false), dw = text_w(dline, s_font_tiny);
  int gap = (192 - hw - dw) / (hw ? 3 : 2);
  if (hw) { health_line(ctx, 34 + gap, 38, true); }
  graphics_context_set_text_color(ctx, GColorLightGray);
  graphics_draw_text(ctx, dline, s_font_tiny, GRect(hw ? 34 + 2 * gap + hw : (w - dw) / 2, 38, dw + 4, 14),
                     GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  // Source and plane count (or a warning): top-right of the map, inside the circle, as on Time 2.
  int stw = status_item(ctx, 0, 0, false);
  status_item(ctx, 228 - stw, TOP_H + 1, true);

  Readout r;
  if (!readout(&r)) {
    graphics_context_set_text_color(ctx, GColorDarkGray);
    graphics_draw_text(ctx, s_src[0] ? "NO TRAFFIC" : "WAITING", s_font_small, GRect(0, y0 + 8, w, 18),
                       GTextOverflowModeFill, GTextAlignmentCenter, NULL);
    return;
  }
  // Line 1: CALLSIGN ROUTE, centered, arrow at the right.
  int cw = text_w(r.p->cs, s_font_small), rw = r.route[0] ? text_w(r.route, s_font_tiny) + 5 : 0;
  int x = (w - cw - rw) / 2;
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, r.p->cs, s_font_small, GRect(x, y0 + 2, cw + 4, 18), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  if (rw) {
    graphics_context_set_text_color(ctx, GColorLightGray);
    graphics_draw_text(ctx, r.route, s_font_tiny, GRect(x + cw + 5, y0 + 5, rw + 4, 14), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  }
  draw_arrow(ctx, GPoint(w / 2 + 86, y0 + 11), r.dxp, r.dyp, r.color);
  // Line 2: ALT (ramp color) DIST, centered. Line 3: SPEED TYPE, where the circle is narrowest.
  static char rest[16], last[24];
  snprintf(rest, sizeof(rest), " %s", r.dist);
  int aw = text_w(r.alt, s_font_small), sw = text_w(rest, s_font_small);
  x = (w - aw - sw) / 2;
  graphics_context_set_text_color(ctx, r.color);
  graphics_draw_text(ctx, r.alt, s_font_small, GRect(x, y0 + 20, aw + 4, 18), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  graphics_context_set_text_color(ctx, GColorLightGray);
  graphics_draw_text(ctx, rest, s_font_small, GRect(x + aw, y0 + 20, sw + 4, 18), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  snprintf(last, sizeof(last), "%s %s", r.spd, r.kind);
  graphics_draw_text(ctx, last, s_font_small, GRect(40, y0 + 37, w - 80, 18), GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}
#else
// Time 2: heart rate and steps left, time centered, battery and date right; source and plane
// count in the map's top-right corner; two readout lines at the bottom.
static void draw_bands(GContext *ctx, GRect b) {
  band_backgrounds(ctx, b);
  int w = b.size.w, y0 = b.size.h - BOT_H;
  static char tline[10], dline[20];
  // Left: Quiet Time icon (only while it is on) before the heart, steps under it.
  int hx = 2;
  if (quiet_time_is_active()) { draw_quiet(ctx, GPoint(0, 0)); hx = 15; }
  heart_item(ctx, hx, 0, true);
  steps_item(ctx, 1, 14, true);
  // Center: the time, centered on the screen.
  time_text(tline, sizeof(tline));
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, tline, s_font_time_s, GRect(0, TIME_Y, w, 28), GTextOverflowModeFill, GTextAlignmentCenter, NULL);
  // Right: battery in the corner, date under it.
  if (s_battery) { draw_battery(ctx, w - 1 - 27, 2); }
  date_text(dline, sizeof(dline));
  graphics_context_set_text_color(ctx, GColorLightGray);
  graphics_draw_text(ctx, dline, s_font_tiny, GRect(w - 83, 14, 80, 14), GTextOverflowModeFill, GTextAlignmentRight, NULL);
  // Map's top-right corner: source and plane count, or a warning.
  int sw = status_item(ctx, 0, 0, false);
  status_item(ctx, w - 3 - sw, TOP_H + 1, true);  // 3 px below the top bar line

  Readout r;
  if (!readout(&r)) {
    graphics_context_set_text_color(ctx, GColorDarkGray);
    graphics_draw_text(ctx, s_src[0] ? "NO TRAFFIC" : "WAITING", s_font_small, GRect(6, y0 + 7, 188, 18),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    return;
  }
  // Line 1: CALLSIGN route ........ 3.2NM [arrow]
  int cw = text_w(r.p->cs, s_font_small), dw = text_w(r.dist, s_font_small);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, r.p->cs, s_font_small, GRect(6, y0 + 1, 110, 18), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  int rx = 6 + cw + 5, room = (176 - dw - 4) - rx;
  if (r.route[0] && text_w(r.route, s_font_tiny) <= room) {
    graphics_context_set_text_color(ctx, GColorLightGray);
    graphics_draw_text(ctx, r.route, s_font_tiny, GRect(rx, y0 + 4, room, 14), GTextOverflowModeFill, GTextAlignmentLeft, NULL);
  }
  graphics_context_set_text_color(ctx, GColorLightGray);
  graphics_draw_text(ctx, r.dist, s_font_small, GRect(96, y0 + 1, 80, 18), GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  draw_arrow(ctx, GPoint(w - 11, y0 + 10), r.dxp, r.dyp, r.color);
  // Line 2: altitude (in its ramp color), speed, type
  graphics_context_set_text_color(ctx, r.color);
  graphics_draw_text(ctx, r.alt, s_font_small, GRect(6, y0 + 16, 90, 18), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_context_set_text_color(ctx, GColorLightGray);
  graphics_draw_text(ctx, r.spd, s_font_small, GRect(96, y0 + 16, 50, 18), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_context_set_text_color(ctx, r.p->type[0] ? GColorLightGray : GColorDarkGray);
  graphics_draw_text(ctx, r.kind, s_font_small, GRect(140, y0 + 16, 56, 18), GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
}
#endif

static void canvas_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  draw_map(ctx, b);
  draw_ring(ctx, b);
  draw_trails(ctx, b);
  draw_planes(ctx, b);
  draw_user(ctx, b);
  draw_bands(ctx, b);
}

// ---------- phone comms ----------
static void request(int cmd) {
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) { return; }
  dict_write_int32(it, MESSAGE_KEY_CMD, cmd);
  app_message_outbox_send();
  s_last_request = time(NULL);
}

// Overnight pause: no background refreshes or alert vibrations between these hours.
static bool night_paused(struct tm *t) {
  if (s_night_from < 0 || s_night_to < 0 || s_night_from == s_night_to) { return false; }
  int h = t->tm_hour;
  if (s_night_from < s_night_to) { return h >= s_night_from && h < s_night_to; }
  return h >= s_night_from || h < s_night_to;  // wraps past midnight
}

static void swap_in_pending(void) {
  free(s_map);
  s_map = s_pending;
  s_map_len = s_pending_total;
  s_map_id = s_pending_id;
  s_unit = s_pending_unit;
  s_pending = NULL;
  s_pending_total = s_pending_got = 0;
  APP_LOG(APP_LOG_LEVEL_INFO, "map %d bytes, mpp10 %d, heap free %d", (int)s_map_len, (int)s_mpp10, (int)heap_bytes_free());
}

static void inbox(DictionaryIterator *it, void *ctx) {
  Tuple *t;
  if ((t = dict_find(it, MESSAGE_KEY_ROAD_STYLE))) { s_road_style = t->value->int32; persist_write_int(P_ROADS, s_road_style); }
  if ((t = dict_find(it, MESSAGE_KEY_SHOW_RING))) { s_show_ring = t->value->int32; persist_write_int(P_RING, s_show_ring); }
  if ((t = dict_find(it, MESSAGE_KEY_INTERVAL_MIN))) { s_interval = t->value->int32 >= 0 ? t->value->int32 : 60; persist_write_int(P_INTERVAL, s_interval); }
  if ((t = dict_find(it, MESSAGE_KEY_LIVE_SECS)) && t->value->int32 >= 0) { s_live_secs = t->value->int32; persist_write_int(P_LIVE, s_live_secs); }
  if ((t = dict_find(it, MESSAGE_KEY_NIGHT_FROM))) { s_night_from = t->value->int32; persist_write_int(P_NIGHT_FROM, s_night_from); }
  if ((t = dict_find(it, MESSAGE_KEY_NIGHT_TO))) { s_night_to = t->value->int32; persist_write_int(P_NIGHT_TO, s_night_to); }
  if ((t = dict_find(it, MESSAGE_KEY_LABELS))) { s_labels = t->value->int32; persist_write_int(P_LABELS, s_labels); }
  if ((t = dict_find(it, MESSAGE_KEY_BATTERY))) { s_battery = t->value->int32; persist_write_int(P_BATTERY, s_battery); }
  if ((t = dict_find(it, MESSAGE_KEY_SHOW_HR))) { s_show_hr = t->value->int32; persist_write_int(P_HR, s_show_hr); }
  if ((t = dict_find(it, MESSAGE_KEY_SHOW_STEPS))) { s_show_steps = t->value->int32; persist_write_int(P_STEPS, s_show_steps); }
  if ((t = dict_find(it, MESSAGE_KEY_RANGE_LABEL))) { s_range_label = t->value->int32; persist_write_int(P_RANGE_LABEL, s_range_label); }
  if ((t = dict_find(it, MESSAGE_KEY_LIGHT_SECS)) && t->value->int32 >= 0) { s_light_secs = t->value->int32; persist_write_int(P_LIGHT, s_light_secs); }
  if ((t = dict_find(it, MESSAGE_KEY_RADIUS_NM)) && t->value->int32 > 0 && !s_zoom_timer) {
    s_radius_nm = t->value->int32;
    s_mpp10 = s_radius_nm * 18520 / MAP_R;
    persist_write_int(P_RADIUS, s_radius_nm);
  }
  if ((t = dict_find(it, MESSAGE_KEY_TOUCH_ZOOM))) { s_touch_zoom = t->value->int32; persist_write_int(P_TOUCH_ZOOM, s_touch_zoom); }
  if ((t = dict_find(it, MESSAGE_KEY_STATUS))) { strncpy(s_status, t->value->cstring, sizeof(s_status) - 1); }

  Tuple *id = dict_find(it, MESSAGE_KEY_MAP_ID);
  Tuple *total = dict_find(it, MESSAGE_KEY_MAP_TOTAL);
  Tuple *chunk = dict_find(it, MESSAGE_KEY_MAP_CHUNK);
  Tuple *planes = dict_find(it, MESSAGE_KEY_PLANES);

  if (id && total) {
    free(s_pending);
    s_pending = NULL;
    s_pending_id = id->value->int32;
    s_pending_total = (uint32_t)total->value->int32;
    s_pending_got = 0;
    Tuple *mpp = dict_find(it, MESSAGE_KEY_MPP10);
    s_pending_mpp10 = mpp ? mpp->value->int32 : s_mpp10;
    Tuple *un = dict_find(it, MESSAGE_KEY_UNIT);
    s_pending_unit = (un && un->value->int32 > 0) ? un->value->int32 : 4;
    if (s_pending_total == 0) {
      swap_in_pending();
    } else {
      s_pending = malloc(s_pending_total);
      if (!s_pending) { strncpy(s_status, "LOW MEMORY", sizeof(s_status) - 1); s_pending_id = -1; }
    }
  }
  if (id && chunk && s_pending && id->value->int32 == s_pending_id) {
    Tuple *off = dict_find(it, MESSAGE_KEY_MAP_OFFSET);
    uint32_t o = off ? (uint32_t)off->value->int32 : 0;
    if (o + chunk->length <= s_pending_total) {
      memcpy(s_pending + o, chunk->value->data, chunk->length);
      s_pending_got += chunk->length;
      if (s_pending_got >= s_pending_total) { swap_in_pending(); }
    }
  }
  if (planes) {
    Tuple *cnt = dict_find(it, MESSAGE_KEY_PLANE_COUNT);
    Tuple *ux = dict_find(it, MESSAGE_KEY_USER_X), *uy = dict_find(it, MESSAGE_KEY_USER_Y);
    Tuple *src = dict_find(it, MESSAGE_KEY_SRC);
    int n = cnt ? cnt->value->int32 : 0;
    if (n > MAX_PLANES) { n = MAX_PLANES; }
    if ((int)planes->length < n * PLANE_BYTES) { n = planes->length / PLANE_BYTES; }
    const uint8_t *d = planes->value->data;
    for (int i = 0; i < n; i++) {
      const uint8_t *q = d + i * PLANE_BYTES;
      Plane *p = &s_planes[i];
      p->x = (int16_t)rd16(q);
      p->y = (int16_t)rd16(q + 2);
      p->alt = (int16_t)rd16(q + 4);
      p->hdg = q[6];
      p->flags = q[7];
      p->cat = q[8];
      p->gs = rd16(q + 10);
      memcpy(p->cs, q + 12, 8);
      p->cs[8] = 0;
      memcpy(p->type, q + 20, 4);
      p->type[4] = 0;
    }
    s_trails_len = 0;  // trails for this update follow in their own message
    s_plane_count = n;
    s_planes_time = time(NULL);
    Tuple *un2 = dict_find(it, MESSAGE_KEY_UNIT);
    if (un2 && un2->value->int32 > 0) { s_unit = un2->value->int32; }
    if (ux) { s_user_x = ux->value->int32; }
    if (uy) { s_user_y = uy->value->int32; }
    if (src) { strncpy(s_src, src->value->cstring, sizeof(s_src) - 1); }
    Tuple *loc = dict_find(it, MESSAGE_KEY_LOC_LABEL);
    if (loc) { strncpy(s_loc_label, loc->value->cstring, sizeof(s_loc_label) - 1); }
  }
  Tuple *tr = dict_find(it, MESSAGE_KEY_TRAILS);
  if (tr) {
    s_trails_len = (tr->length > 1 && tr->length <= TRAIL_MAX) ? tr->length : 0;
    if (s_trails_len) { memcpy(s_trails, tr->value->data, s_trails_len); }
  }
  // Route and type for the nearest plane arrive a moment after the planes (looked up on the phone).
  Tuple *ncs = dict_find(it, MESSAGE_KEY_NEAR_CS);
  if (ncs) {
    strncpy(s_route_cs, ncs->value->cstring, sizeof(s_route_cs) - 1);
    Tuple *rt = dict_find(it, MESSAGE_KEY_ROUTE);
    strncpy(s_route, rt ? rt->value->cstring : "", sizeof(s_route) - 1);
    Tuple *ty = dict_find(it, MESSAGE_KEY_NEAR_TYPE);
    if (ty && ty->value->cstring[0]) {
      for (int i = 0; i < s_plane_count; i++) {
        if (strncmp(s_planes[i].cs, s_route_cs, 8) == 0 && !s_planes[i].type[0]) {
          strncpy(s_planes[i].type, ty->value->cstring, 4);
          s_planes[i].type[4] = 0;
        }
      }
    }
  }
  Tuple *al = dict_find(it, MESSAGE_KEY_ALERT);
  if (al && al->value->cstring[0]) {
    Tuple *kind = dict_find(it, MESSAGE_KEY_ALERT_KIND);
    int k = kind ? (int)kind->value->int32 : 5;
    time_t now = time(NULL);
    // Keep a more urgent alert on screen (1 = emergency ... 5 = watchlist); the new one still vibrates.
    if (now >= s_alert_until || k <= s_alert_kind) {
      strncpy(s_alert, al->value->cstring, sizeof(s_alert) - 1);
      s_alert_until = now + 60;
      s_alert_kind = k;
    }
    if (!night_paused(localtime(&now))) {
      if (k == 1) { vibes_long_pulse(); } else { vibes_double_pulse(); }
    }
  }
  layer_mark_dirty(s_canvas);
}

static void hello_timer(void *data) { request(CMD_HELLO); }

// ---------- touch ----------
static void select_plane(int i) {
  if (i <= 0) { s_sel_cs[0] = 0; return; }  // index 0 is the nearest: back to automatic
  strncpy(s_sel_cs, s_planes[i].cs, 8);
  s_sel_cs[8] = 0;
  s_sel_time = time(NULL);
}

static void handle_tap(GPoint pt) {
  if (!s_plane_count) { return; }
  GRect b = layer_get_bounds(s_canvas);
  if (pt.y >= b.size.h - BOT_H) {
    // Tapping the readout steps through aircraft from nearest outward.
    select_plane((selected_index() + 1) % s_plane_count);
  } else if (pt.y >= TOP_H) {
    int32_t age = (int32_t)(time(NULL) - s_planes_time);
    int best = -1;
    int32_t best_d = 22 * 22;  // finger-sized hit radius in px
    for (int i = 0; i < s_plane_count; i++) {
      GPoint c = plane_pos(b, &s_planes[i], age);
      int32_t dx = c.x - pt.x, dy = c.y - pt.y, d = dx * dx + dy * dy;
      if (d < best_d) { best_d = d; best = i; }
    }
    if (best >= 0) {
      if (best == 0) { s_sel_cs[0] = 0; } else { select_plane(best); }
    } else {
      s_sel_cs[0] = 0;  // empty map: back to the nearest
    }
  }
  layer_mark_dirty(s_canvas);
}

static void zoom_send(void *data) {
  s_zoom_timer = NULL;
  DictionaryIterator *it;
  if (app_message_outbox_begin(&it) != APP_MSG_OK) { return; }
  dict_write_int32(it, MESSAGE_KEY_CMD, CMD_ZOOM);
  dict_write_int32(it, MESSAGE_KEY_RADIUS_NM, s_radius_nm);
  app_message_outbox_send();
  s_last_request = time(NULL);
}

// One range step per swipe; the view rescales now, the phone rebuilds the map shortly after.
static void zoom_step(int dir) {
  int n = (int)ARRAY_LENGTH(RANGES), idx = 0;
  for (int i = 0; i < n; i++) { if (RANGES[i] <= s_radius_nm) { idx = i; } }
  idx += dir;
  if (idx < 0 || idx >= n) { return; }
  s_radius_nm = RANGES[idx];
  s_mpp10 = s_radius_nm * 18520 / MAP_R;
  persist_write_int(P_RADIUS, s_radius_nm);
  layer_mark_dirty(s_canvas);
  if (s_zoom_timer) { app_timer_reschedule(s_zoom_timer, 1200); }
  else { s_zoom_timer = app_timer_register(1200, zoom_send, NULL); }
}

static void touch_handler(const TouchEvent *e, void *context) {
  if (e->type == TouchEvent_Touchdown) {
    light_hold();
    s_touch_start = GPoint(e->x, e->y);
    s_touch_last = s_touch_start;
    s_touch_moved = false;
  } else if (e->type == TouchEvent_PositionUpdate) {
    s_touch_last = GPoint(e->x, e->y);
    if (abs(e->x - s_touch_start.x) > 8 || abs(e->y - s_touch_start.y) > 8) { s_touch_moved = true; }
  } else if (e->type == TouchEvent_Liftoff) {
    if (!s_touch_moved) { handle_tap(s_touch_start); return; }
    int dx = s_touch_last.x - s_touch_start.x, dy = s_touch_last.y - s_touch_start.y;
    GRect b = layer_get_bounds(s_canvas);
    bool on_map = s_touch_start.y >= TOP_H && s_touch_start.y < b.size.h - BOT_H;
    if (!on_map || !s_touch_zoom) { return; }
    bool vertical = abs(dy) >= 25 && abs(dy) > 2 * abs(dx);
    bool horizontal = abs(dx) >= 25 && abs(dx) > 2 * abs(dy);
    if ((s_touch_zoom == 1 || s_touch_zoom == 2) && vertical) {
      bool in = (dy < 0) == (s_touch_zoom == 1);
      zoom_step(in ? -1 : 1);
    } else if ((s_touch_zoom == 3 || s_touch_zoom == 4) && horizontal) {
      bool in = (dx > 0) == (s_touch_zoom == 3);
      zoom_step(in ? -1 : 1);
    }
  }
}

// ---------- events ----------
static void tick(struct tm *t, TimeUnits changed);

// Live window: after a wrist flick, refetch every few seconds and redraw every second so planes move.
static void live_start(void) {
  time_t now = time(NULL);
  bool was_live = now < s_live_until;
  s_live_until = now + s_live_secs;
  if (now - s_last_request >= 3) { request(CMD_REFRESH); }
  s_live_next = now + LIVE_FETCH_S;
  if (!was_live) { tick_timer_service_subscribe(SECOND_UNIT, tick); }
}

static void tick(struct tm *t, TimeUnits changed) {
  time_t now = time(NULL);
  if (s_sel_cs[0] && now - s_sel_time > SELECT_TIMEOUT_S) { s_sel_cs[0] = 0; }
  if (s_live_until) {
    if (now >= s_live_until) {
      s_live_until = 0;
      tick_timer_service_subscribe(MINUTE_UNIT, tick);
    } else if (now >= s_live_next) {
      request(CMD_REFRESH);
      s_live_next = now + LIVE_FETCH_S;
    }
  }
  if (changed & MINUTE_UNIT) {
    // Background refresh (0 = off), skipped overnight when the pause is on.
    if (s_interval > 0 && !night_paused(t) && ++s_minutes >= s_interval) {
      s_minutes = 0;
      if (now - s_last_request >= 20) { request(CMD_REFRESH); }
    }
  }
  layer_mark_dirty(s_canvas);
}

static void light_off(void *data) { s_light_timer = NULL; light_enable(false); }

// The system backlight timeout is short; hold the light for the chosen time so the map is readable.
static void light_hold(void) {
  if (s_light_secs <= 0) { return; }
  light_enable(true);
  if (s_light_timer) { app_timer_reschedule(s_light_timer, s_light_secs * 1000); }
  else { s_light_timer = app_timer_register(s_light_secs * 1000, light_off, NULL); }
}

static void tap(AccelAxisType axis, int32_t dir) {
  light_hold();
  if (s_live_secs > 0) { live_start(); }  // 0 = live window off
}

static void battery(BatteryChargeState st) { if (s_battery) { layer_mark_dirty(s_canvas); } }

static void bt(bool connected) {
  s_connected = connected;
  layer_mark_dirty(s_canvas);
}

static void window_load(Window *w) {
  Layer *root = window_get_root_layer(w);
  s_canvas = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_canvas, canvas_update);
  layer_add_child(root, s_canvas);
}

static void window_unload(Window *w) { layer_destroy(s_canvas); }

static void init(void) {
  if (persist_exists(P_ROADS)) { s_road_style = persist_read_int(P_ROADS); }
  if (persist_exists(P_RING)) { s_show_ring = persist_read_int(P_RING); }
  if (persist_exists(P_INTERVAL)) { s_interval = persist_read_int(P_INTERVAL); }
  if (persist_exists(P_RADIUS)) { s_radius_nm = persist_read_int(P_RADIUS); }
  if (persist_exists(P_TOUCH_ZOOM)) { s_touch_zoom = persist_read_int(P_TOUCH_ZOOM); }
  if (persist_exists(P_LIVE)) { s_live_secs = persist_read_int(P_LIVE); }
  if (persist_exists(P_NIGHT_FROM)) { s_night_from = persist_read_int(P_NIGHT_FROM); }
  if (persist_exists(P_NIGHT_TO)) { s_night_to = persist_read_int(P_NIGHT_TO); }
  if (persist_exists(P_LABELS)) { s_labels = persist_read_int(P_LABELS); }
  if (persist_exists(P_BATTERY)) { s_battery = persist_read_int(P_BATTERY); }
  if (persist_exists(P_HR)) { s_show_hr = persist_read_int(P_HR); }
  if (persist_exists(P_STEPS)) { s_show_steps = persist_read_int(P_STEPS); }
  if (persist_exists(P_RANGE_LABEL)) { s_range_label = persist_read_int(P_RANGE_LABEL); }
  if (persist_exists(P_LIGHT)) { s_light_secs = persist_read_int(P_LIGHT); }
  if (s_interval < 0) { s_interval = 60; }
  if (s_live_secs < 0) { s_live_secs = 10; }
  if (s_radius_nm <= 0) { s_radius_nm = 10; }
  s_mpp10 = s_radius_nm * 18520 / MAP_R;

  s_font_time = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_TIME_30));
  s_font_time_s = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_TIME_22));
  s_font_small = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_SMALL_14));
  s_font_tiny = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_FONT_TINY_11));
  s_jet = gpath_create(&JET_INFO);
  s_heavy = gpath_create(&HEAVY_INFO);
  s_light = gpath_create(&LIGHT_INFO);
  s_other = gpath_create(&OTHER_INFO);

  s_window = window_create();
  window_set_background_color(s_window, GColorBlack);
  window_set_window_handlers(s_window, (WindowHandlers) { .load = window_load, .unload = window_unload });
  window_stack_push(s_window, true);

  app_message_register_inbox_received(inbox);
  app_message_open(2048, 64);
  tick_timer_service_subscribe(MINUTE_UNIT, tick);
  accel_tap_service_subscribe(tap);
  battery_state_service_subscribe(battery);
  if (WATCHFACE_TOUCH) { touch_service_subscribe(touch_handler, NULL); }
  connection_service_subscribe((ConnectionHandlers) { .pebble_app_connection_handler = bt });
  s_connected = connection_service_peek_pebble_app_connection();
  app_timer_register(3000, hello_timer, NULL);
}

static void deinit(void) {
  tick_timer_service_unsubscribe();
  accel_tap_service_unsubscribe();
  battery_state_service_unsubscribe();
  if (WATCHFACE_TOUCH) { touch_service_unsubscribe(); }
  if (s_light_timer) { app_timer_cancel(s_light_timer); }
  light_enable(false);
  connection_service_unsubscribe();
  window_destroy(s_window);
  gpath_destroy(s_jet); gpath_destroy(s_heavy); gpath_destroy(s_light); gpath_destroy(s_other);

  fonts_unload_custom_font(s_font_time);
  fonts_unload_custom_font(s_font_time_s);
  fonts_unload_custom_font(s_font_small);
  fonts_unload_custom_font(s_font_tiny);
  free(s_map);
  free(s_pending);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
