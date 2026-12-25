/*
 * bos_extras.c - Blades of Steel's additions to the NESRecomp cycle host
 * (cyc_host_extras.h). Presentation and observation only, except Period
 * length (below), the one option that changes the game itself. Adapted from
 * DD2Recomp's dd2_extras.c.
 *
 *   Logs          --scroll-log FILE: one line per frame (scroll X/Y the PPU
 *                 drew the playfield with, its steps, the playfield rows,
 *                 sprites on screen, the busiest line's sprite count, the
 *                 smoother's shifts). --oam-log FILE: the frame's 64 OAM
 *                 entries. Both are for measuring the game.
 *
 *   Edge crop     config.ini [Game] OverscanTop/Bottom/Left/Right (default 8
 *                 each), --overscan T,B,L,R for one run.
 *
 *   No flicker    [Game] NoSpriteLimit (default 1): the NES draws at most 8
 *                 sprites per line, and the game takes turns when more share
 *                 a line (the flashing players). This redraws the picture
 *                 from the background and every sprite, every frame.
 *                 [Game] SpriteOrder: which sprite is on top where two
 *                 overlap. 0 the game's OAM order (changes every frame if
 *                 the game rotates its list), 1 (default) lower on screen in
 *                 front (players nearer the camera cover the ones behind).
 *
 *   Flash soften  [Game] FlashSoften: the game flashes the player with the
 *                 puck by switching him to a bright palette 2 frames in 6.
 *                 0 as the game, 1 a soft tint, 2 no flash, 3 a
 *                 slow pulse (fades in and out 1.25 times a second), 4 (default) a
 *                 steady glow (no flashing at all). [Game] FlashColour: the
 *                 highlight's colour, 0 the game's white, 1 (default) gold,
 *                 2 sky blue, 3 green, 4 pink, 5 lavender.
 *
 *   Smooth camera [Game] SmoothCamera: 0 off, 1 calm, 2 calmer, 3 (default) slowest.
 *                 An eased camera (see "the eased camera" below); vertical
 *                 steps use a small smoother (SmoothMargin px, cropped).
 *
 *   Player glide  [Game] CharGlide: with PresentRate above 60, players glide
 *                 between the game's 60 Hz positions. 0 off, 1 (default)
 *                 smooth (up to 1/60 s behind), 2 low lag (predicts).
 *
 *   High refresh  [Game] PresentRate (0 = 60, or 120/180/240): extra
 *                 pictures between the NES's frames in which the camera
 *                 moves on a fraction of a pixel. The picture is always
 *                 drawn at PresentScale (4) times the NES size.
 *
 *   Period length [Game] PeriodMinutes (5 = default, 10, 15 or 20 = the game's; also
 *                 --period N): the clock is BCD digits in RAM $C0 $C1 : $C2
 *                 $C3 (minutes tens, ones : seconds tens, ones), one game
 *                 second every 8 frames ($C6AD, decrement of $63 from 7), so
 *                 20:00 is 9600 frames = 2:40 of real time. Only $CEA7 sets
 *                 it (LDA #$02 / STA $C0, zeros into $C1-$C3) at each
 *                 period's start. When the clock has just become 20:00,
 *                 frame_begin writes the chosen minutes before the next frame
 *                 runs (cyc_mod_poke). The game ends the period at 00:00 as
 *                 usual. Takes effect from the next period.
 */
#include "cyc_host_extras.h"
#include "cyc_core.h"
#include "cyc_render.h"
#include "cyc_mod.h"
#include "bos_smooth.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>

enum {
    NES_W = 256,
    NES_H = 240,
    CROP_MAX = 64,
    SCROLL_W = 512,          /* playfield X spans two nametables, 0-511 */
    SCROLL_H = 480,          /* playfield Y, 0-479 */
    MIN_PLAYFIELD = 64,      /* rows of one continuous scroll to count as the rink */
    SCALE_MAX = 6,
};

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* ---- settings ---- */
typedef struct { int top, bottom, left, right; } Crop;
#define BOS_DEFAULT_CROP { 8, 8, 8, 8 }
static Crop s_crop_saved = BOS_DEFAULT_CROP, s_crop = BOS_DEFAULT_CROP;
static int  s_smooth_saved = 3, s_smooth = 3;   /* 0 off, 1 calm, 2 calmer, 3 slowest */
static int  s_unlimit_saved = 1, s_unlimit = 1;
static int  s_order_saved = 1, s_order = 1;
static int  s_rate_saved, s_present_rate;
static int  s_scale_saved = 4, s_scale = 4;
static int  s_margin_saved = BOS_SMOOTH_MARGIN, s_margin = BOS_SMOOTH_MARGIN;
static int  s_period_saved = 5, s_period = 5;     /* period length, game minutes: 5 (default) /10/15/20 (the game's) */
static int period_ok(int v) { return v == 5 || v == 10 || v == 15 || v == 20; }

/* ---- per-frame state ---- */
static CycHostExtras s_extras;              /* defined at the end */
static int           s_line = 120;          /* playfield line sampled */
static BosSmooth     s_smy;             /* vertical: the small-margin smoother */
static int           s_prev_x = -1, s_prev_y = -1;
static int           s_top = -1, s_bot = -1; /* playfield rows [s_top, s_bot) */
static double        s_phase;               /* fraction of a frame since the machine frame */

static uint32_t s_bg[NES_W * NES_H];
static uint8_t  s_layer_at[NES_W * NES_H];  /* sprite pixel: 1 in front of the background, 2 behind */
static uint32_t s_layer[NES_W * NES_H];

/* Line y continues the playfield drawn on line y - 1: same X, next Y. */
static bool continues(int y)
{
    if (!(cyc_render_line_mask(y) & 0x08) || !(cyc_render_line_mask(y - 1) & 0x08)) return false;
    if (cyc_render_line_scroll_x(y) != cyc_render_line_scroll_x(y - 1)) return false;
    return cyc_render_line_scroll_y(y) == (cyc_render_line_scroll_y(y - 1) + 1) % SCROLL_H;
}

/* The scrolling part of the screen around s_line (the rink), or none. */
static void find_playfield(void)
{
    s_top = s_bot = -1;
    if (!(cyc_render_line_mask(s_line) & 0x08)) return;
    int t = s_line, b = s_line + 1;
    while (t > 0 && continues(t)) --t;
    while (b < NES_H && continues(b)) ++b;
    if (b - t < MIN_PLAYFIELD) return;
    s_top = t;
    s_bot = b;
}

/* ---- the frame's snapshot ----
 * Everything an in-between picture needs, copied when the machine frame
 * ends (prepare). The window runs the next machine frame on another thread
 * while it shows in-between pictures (present_from_snapshot), so present
 * reads only this, never the live machine. */
static uint32_t s_snap_native[NES_W * NES_H];
static uint8_t  s_snap_bgop[NES_W * NES_H];
static uint8_t  s_snap_oam[256];
static uint8_t  s_snap_chr[0x2000];
static uint8_t  s_snap_mask[NES_H], s_snap_tall[NES_H];
static uint16_t s_snap_table[NES_H];
static int      s_snap_sx[NES_H], s_snap_wy[NES_H];
static uint32_t s_snap_col[32];

static void snapshot(const uint32_t *native)
{
    memcpy(s_snap_native, native, sizeof(s_snap_native));
    memcpy(s_snap_bgop, cyc_frame_bg_opaque(), sizeof(s_snap_bgop));
    memcpy(s_snap_oam, cyc_render_oam(), sizeof(s_snap_oam));
    for (int a = 0; a < 0x2000; ++a) s_snap_chr[a] = cyc_render_chr((uint16_t)a);
    for (int y = 0; y < NES_H; ++y) {
        s_snap_mask[y] = cyc_render_line_mask(y);
        s_snap_tall[y] = cyc_render_line_sprite16(y);
        s_snap_table[y] = cyc_render_line_sprite_table(y);
        s_snap_sx[y] = cyc_render_line_scroll_x(y);
        s_snap_wy[y] = cyc_render_line_scroll_y(y);
    }
    for (int i = 0; i < 32; ++i) s_snap_col[i] = cyc_render_color(i);
}

/* ---- flash softening (FlashSoften) ----
 * Measured (oam.log): the game flashes a player by switching his sprites
 * from his team's palette (0 or 1) to palette 3 for 2 frames out of every 6.
 * Each frame this matches every palette-3 sprite to the same tile in the
 * previous frame (allowing for the camera's step and a few px of movement);
 * if that one had another palette, or was itself a flash, the sprite is
 * flashing and s_base[slot] holds his own palette. Drawing then mixes the
 * flash colour into his own (1: soft) or leaves it out (2: none). Sprites
 * that are always palette 3 never match a different palette, so they stay. */
enum { FLASH_REACH = 8, FLASH_MAX_RUN = 3, FLASH_SOFT_PERCENT = 30,
       FLASH_HOLD = 8,           /* frames a player counts as flashing after his last flash */
       PULSE_PERIOD = 48,        /* frames per slow pulse (1.25 a second) */
       PULSE_PERCENT = 70 };     /* strongest mix of the flash colour in a pulse */
enum { SOFT_OFF, SOFT_SOFT, SOFT_NONE, SOFT_PULSE, SOFT_STEADY, SOFT_MODES };
enum { STEADY_PERCENT = 45 };    /* Steady glow: a constant mix of the highlight colour */
/* Highlight colour for Soft / Slow pulse / Steady glow: 0 the game's own
 * flash colours, else a calm tint (ARGB). */
static const uint32_t TINTS[] = { 0, 0xFFF2C94Cu, 0xFF6FB7E8u, 0xFF7FD28Cu, 0xFFE89AC7u, 0xFFB79CF0u };
enum { TINT_COUNT = (int)(sizeof(TINTS) / sizeof(TINTS[0])) };
static int s_tint_saved = 1, s_tint = 1;   /* gold */
typedef struct { uint8_t y, tile, attr, x; int8_t base; uint8_t run, age; } FlSprite;
static FlSprite s_fl_prev[64];
static int      s_fl_prev_n, s_flashing;
static int8_t   s_base[64];      /* flashing now: the player's own palette, else -1 */
static int8_t   s_own[64];       /* the sprite's own palette (base, or its palette) */
static uint8_t  s_age[64];       /* frames since the sprite last flashed, 255: not flashing */
static int      s_soft_saved = SOFT_STEADY, s_soft = SOFT_STEADY;

static bool touching(const uint8_t *a, const uint8_t *b, int h)
{
    return a[3] <= b[3] + 9 && b[3] <= a[3] + 9 && a[0] <= b[0] + h + 1 && b[0] <= a[0] + h + 1;
}

static void flash_frame(bool on, int dx, int dy)
{
    const uint8_t *oam = cyc_render_oam();
    FlSprite cur[64];
    int n = 0;
    s_flashing = 0;
    if (!on) dx = dy = 0;
    for (int slot = 0; slot < 64; ++slot) {
        const uint8_t *o = oam + slot * 4;
        s_base[slot] = -1;
        s_own[slot] = (int8_t)(o[2] & 3);
        s_age[slot] = 255;
        if (o[0] >= 0xEF) continue;
        FlSprite c = { o[0], o[1], o[2], o[3], -1, 0, 255 };
        int best = -1, bd = 1 << 30;
        for (int j = 0; j < s_fl_prev_n; ++j) {
            const FlSprite *p = &s_fl_prev[j];
            if (p->tile != o[1] || ((p->attr ^ o[2]) & 0xC0)) continue;
            int ex = o[3] - (p->x - dx), ey = o[0] - (p->y - dy);
            if (abs(ex) > FLASH_REACH || abs(ey) > FLASH_REACH) continue;
            int d = abs(ex) + abs(ey);
            if (d < bd) { bd = d; best = j; }
        }
        const FlSprite *p = best >= 0 ? &s_fl_prev[best] : NULL;
        if ((o[2] & 3) == 3) {
            /* Palette 3: a flash if the same sprite had a team palette (or was flashing). */
            if (p && (p->attr & 3) != 3) { c.base = (int8_t)(p->attr & 3); c.run = 1; }
            else if (p && p->base >= 0 && p->run < FLASH_MAX_RUN) { c.base = p->base; c.run = (uint8_t)(p->run + 1); }
            if (c.base >= 0) c.age = 0;
        } else if (p && p->age < FLASH_HOLD && (p->base == (int8_t)(o[2] & 3) || (p->attr & 3) == (o[2] & 3))) {
            c.age = (uint8_t)(p->age + 1);            /* between flashes: still the flashing player */
        }
        s_base[slot] = c.base;
        if (c.base >= 0) s_own[slot] = c.base;
        s_age[slot] = c.age;
        cur[n++] = c;
    }
    memcpy(s_fl_prev, cur, sizeof(cur[0]) * (size_t)n);
    s_fl_prev_n = n;

    /* A sprite that changed tile this frame (animation) has no match: give
     * it the flashing state of a touching sprite of the same player, so a
     * flash or pulse covers the whole player. */
    int h = cyc_render_line_sprite16(120) ? 16 : 8;
    for (int pass = 0; pass < 4; ++pass) {
        bool grew = false;
        for (int a = 0; a < 64; ++a) {
            const uint8_t *oa = oam + a * 4;
            if (oa[0] >= 0xEF || s_age[a] <= FLASH_HOLD) continue;
            for (int b = 0; b < 64; ++b) {
                const uint8_t *ob = oam + b * 4;
                if (b == a || ob[0] >= 0xEF || s_age[b] > FLASH_HOLD || !touching(oa, ob, h)) continue;
                bool pal3 = (oa[2] & 3) == 3;
                if (!pal3 && s_own[b] != (int8_t)(oa[2] & 3)) continue;
                if (pal3 && s_base[b] < 0) continue;  /* only a flashing neighbour vouches for palette 3 */
                s_age[a] = s_age[b];
                if (pal3) { s_base[a] = s_own[a] = s_own[b]; }
                grew = true;
                break;
            }
        }
        if (!grew) break;
    }
    for (int i = 0; i < 64; ++i) s_flashing += s_age[i] <= FLASH_HOLD;
}

static uint32_t mix(uint32_t a, uint32_t b, int pb)   /* pb percent of b */
{
    uint32_t out = a & 0xFF000000u;
    for (int sh = 0; sh < 24; sh += 8) {
        int ca = (int)((a >> sh) & 255), cb = (int)((b >> sh) & 255);
        out |= (uint32_t)((ca * (100 - pb) + cb * pb) / 100) << sh;
    }
    return out;
}

static long s_frame;
static int pulse_percent(void)
{
    double t = (double)(s_frame % PULSE_PERIOD) / PULSE_PERIOD;
    return (int)lround(PULSE_PERCENT * (0.5 - 0.5 * cos(2.0 * 3.14159265358979 * t)));
}

static bool flash_touched(int slot)
{
    if (!s_soft) return false;
    if (s_soft == SOFT_PULSE || s_soft == SOFT_STEADY) return s_age[slot] <= FLASH_HOLD;
    return s_base[slot] >= 0;
}

static uint32_t sprite_colour(int slot, unsigned attr, int v)
{
    uint32_t c = s_snap_col[16 + (int)(attr & 3) * 4 + v];
    if (!flash_touched(slot)) return c;
    uint32_t own = s_snap_col[16 + s_own[slot] * 4 + v];
    uint32_t flash = s_tint ? TINTS[s_tint] : s_snap_col[16 + 3 * 4 + v];
    if (s_soft == SOFT_NONE) return own;
    if (s_soft == SOFT_SOFT) return mix(own, flash, FLASH_SOFT_PERCENT);
    if (s_soft == SOFT_STEADY) return mix(own, flash, STEADY_PERCENT);
    return mix(own, flash, pulse_percent());
}

/* ---- sprites ---- */
static int s_slots[64], s_nslots;          /* visible sprites, top priority first */

/* Lower on screen in front. The game rotates its sprite list every frame,
 * so ties (same row) are broken by X, tile and attributes, never by slot:
 * the same overlap draws the same way every frame. */
static bool in_front(const uint8_t *a, const uint8_t *b)
{
    if (a[0] != b[0]) return a[0] > b[0];
    if (a[3] != b[3]) return a[3] < b[3];
    if (a[1] != b[1]) return a[1] < b[1];
    return a[2] < b[2];
}

static void sprite_order(void)
{
    const uint8_t *oam = cyc_render_oam();
    s_nslots = 0;
    for (int slot = 0; slot < 64; ++slot)
        if (oam[slot * 4] < 0xEF) s_slots[s_nslots++] = slot;
    if (s_order != 1) return;
    for (int i = 1; i < s_nslots; ++i) {
        int v = s_slots[i], j = i;
        while (j > 0 && in_front(oam + v * 4, oam + s_slots[j - 1] * 4)) { s_slots[j] = s_slots[j - 1]; --j; }
        s_slots[j] = v;
    }
}

/* ---- character glide (CharGlide) ----
 * Measured (oam.log): players move every frame (60 Hz), mostly 1-3 px, so
 * at 120/180/240 pictures per second they hop while the rink glides. Each
 * frame this matches every sprite to the same tile in the previous frame in
 * rink coordinates (screen + camera), groups touching sprites into players,
 * and lets a player glide only when 70% of his matched pieces agree on one
 * movement; all his pieces then use it (a piece that changed pose too), so a
 * player never tears. Unsure players are drawn where the game put them.
 *   1 Smooth:  in-between pictures show players between the previous and
 *              the current frame (drawn up to 1/60 s behind the game).
 *   2 Low lag: they continue the current movement (never behind; can be a
 *              fraction of a pixel off for one picture when a player turns). */
/* GL_AGREE: the commonest movement must have at least this share of the matched
 * pieces, and at least 2 of them (or be the only one). It was 70: one piece matched
 * to a team-mate's identical tile (2 of 3 = 66%) threw the whole player out, 13% of
 * player-frames (glidesim); 50 with 2 pieces: 3.8%. */
enum { GL_REACH = 10, GL_AGREE = 50 };
enum { GLIDE_OFF, GLIDE_SMOOTH, GLIDE_LOWLAG, GLIDE_MODES };
typedef struct { uint8_t y, tile, attr, x; } GlSprite;
static GlSprite s_gl_prev[64];
static int      s_gl_prev_n, s_gliding;
static int8_t   s_gdx[64], s_gdy[64];    /* per slot: the player's movement this frame, px */
static bool     s_gl_ok[64];
/* Even glide (Smooth): the game moves players unevenly (measured on oam.log:
 * 0,1,0,1 and 2,3,3,2 px a frame are the commonest patterns; the speed
 * changes from one frame to the next 68% of the time while moving), so a
 * glide that spreads each frame's own step lurches 60 times a second against
 * the smooth camera. Instead each player moves at his average speed over the
 * last GL_AVG_N steps, eased (GL_EASE), and stays within GL_LAG px behind the
 * game's position, never ahead. Offline (tools/glidesim on oam.log): speed
 * changes 68% -> 9% of frames, lag <= 2 px. A player's state follows his
 * matched pieces from frame to frame. Drawn offset from the game's position
 * at phase p: s_gs + (s_ge - s_gs) * p (Low lag: 0 .. the frame's step). */
enum { GL_AVG_N = 4 };
#define GL_LAG  2.0
#define GL_EASE 0.5
typedef struct { float v[2], o[2]; int8_t h[2][GL_AVG_N]; uint8_t n; } GlState;
static GlState  s_gl_prev_st[64];         /* parallel to s_gl_prev */
static float    s_gsx[64], s_gex[64], s_gsy[64], s_gey[64];   /* per slot: offset at phase 0 and 1 */
static int      s_glide_saved = GLIDE_SMOOTH, s_glide = GLIDE_SMOOTH;

/* The puck (tile $02, palette 0; measured on oam.log): when it touches a player
 * the touching rule made it part of him, but its own step differs from his in
 * 31% of those frames (often 3-8 px), so it jumped at every frame boundary. It
 * always glides on its own, is matched only to the previous frame's puck, and
 * within GL_PUCK_REACH (shots move it more than 10 px a frame). */
enum { BOS_PUCK_TILE = 0x02, GL_PUCK_REACH = 24 };
static bool is_puck(uint8_t tile, uint8_t attr) { return tile == BOS_PUCK_TILE && !(attr & 0x03); }

/* One frame of a mover's even glide: step = his movement this frame (px);
 * gs/ge = his drawn offset from the game's position at phase 0 and 1. */
static void gl_even(GlState *st, const int step[2], float gs[2], float ge[2])
{
    for (int a = 0; a < 2; ++a) {
        for (int q = GL_AVG_N - 1; q > 0; --q) st->h[a][q] = st->h[a][q - 1];
        st->h[a][0] = (int8_t)step[a];
    }
    if (st->n < GL_AVG_N) st->n++;
    for (int a = 0; a < 2; ++a) {
        double avg = 0;
        for (int q = 0; q < st->n; ++q) avg += st->h[a][q];
        avg /= st->n;
        double s0 = st->o[a] - step[a];                 /* where he is shown now, from the game's position */
        double v = st->v[a] + GL_EASE * (avg - st->v[a]);
        double e = s0 + v;
        double lo = avg >= 0 ? -GL_LAG : 0, hi = avg >= 0 ? 0 : GL_LAG;
        if (e < lo) e = lo;
        if (e > hi) e = hi;
        st->v[a] = (float)(e - s0);
        st->o[a] = (float)e;
        gs[a] = (float)s0;
        ge[a] = (float)e;
        if (s_glide != GLIDE_SMOOTH) { gs[a] = 0; ge[a] = (float)step[a]; }
    }
}

static int gl_find(int *parent, int i) { while (parent[i] != i) i = parent[i] = parent[parent[i]]; return i; }

static void glide_frame(bool on, int dx, int dy)
{
    const uint8_t *oam = cyc_render_oam();
    memset(s_gdx, 0, sizeof(s_gdx));
    memset(s_gdy, 0, sizeof(s_gdy));
    memset(s_gl_ok, 0, sizeof(s_gl_ok));
    memset(s_gsx, 0, sizeof(s_gsx)); memset(s_gex, 0, sizeof(s_gex));
    memset(s_gsy, 0, sizeof(s_gsy)); memset(s_gey, 0, sizeof(s_gey));
    GlState st_new[64];
    memset(st_new, 0, sizeof(st_new));
    s_gliding = 0;
    int vis[64], nv = 0;
    for (int slot = 0; slot < 64; ++slot) if (oam[slot * 4] < 0xEF) vis[nv++] = slot;

    if (on) {
        int mx[64], my[64], mj[64], nj[64], nd[64];
        bool has[64];
        for (int i = 0; i < nv; ++i) {
            const uint8_t *o = oam + vis[i] * 4;
            int bd = 1 << 30;
            bool puck = is_puck(o[1], o[2]);
            int reach = puck ? GL_PUCK_REACH : GL_REACH;
            has[i] = false;
            nj[i] = -1;
            nd[i] = 1 << 30;
            for (int j = 0; j < s_gl_prev_n; ++j) {
                const GlSprite *p = &s_gl_prev[j];
                if (puck != is_puck(p->tile, p->attr)) continue;  /* the puck only to the puck */
                int ex = o[3] - p->x + dx, ey = o[0] - p->y + dy;
                if (abs(ex) <= reach && abs(ey) <= reach && abs(ex) + abs(ey) < nd[i]) {
                    nd[i] = abs(ex) + abs(ey);                   /* nearest piece, any tile */
                    nj[i] = j;
                }
                if (p->tile != o[1] || ((p->attr ^ o[2]) & 0xC0)) continue;   /* palette may flash */
                if (abs(ex) > reach || abs(ey) > reach) continue;
                int d = abs(ex) + abs(ey);
                if (d < bd) { bd = d; mx[i] = ex; my[i] = ey; mj[i] = j; has[i] = true; }
            }
        }
        /* Players: touching sprites. */
        int parent[64];
        int h = cyc_render_line_sprite16(120) ? 16 : 8;
        for (int i = 0; i < nv; ++i) parent[i] = i;
        for (int i = 0; i < nv; ++i)
            for (int j = i + 1; j < nv; ++j)
                if (touching(oam + vis[i] * 4, oam + vis[j] * 4, h) &&
                    !is_puck(oam[vis[i] * 4 + 1], oam[vis[i] * 4 + 2]) && !is_puck(oam[vis[j] * 4 + 1], oam[vis[j] * 4 + 2]))
                    parent[gl_find(parent, i)] = gl_find(parent, j);
        for (int r = 0; r < nv; ++r) {
            if (gl_find(parent, r) != r) continue;
            int m = 0, top = -1, topn = 0;
            for (int i = 0; i < nv; ++i) {
                if (gl_find(parent, i) != r || !has[i]) continue;
                ++m;
                int n = 0;
                for (int j = 0; j < nv; ++j)
                    if (gl_find(parent, j) == r && has[j] && mx[j] == mx[i] && my[j] == my[i]) ++n;
                if (n > topn) { topn = n; top = i; }
            }
            bool sure = m && topn * 100 >= m * GL_AGREE && (topn >= 2 || m == 1);
            /* the player's even glide, carried on from his matched piece; when his
             * pieces can't tell this frame (a pose change), from his nearest piece,
             * at his recent speed, rather than snapping back and starting again */
            GlState st;
            int step[2];
            if (sure) {
                st = s_gl_prev_st[mj[top]];
                step[0] = mx[top];
                step[1] = my[top];
            } else {
                int nb = -1, nbd = 1 << 30;
                for (int i = 0; i < nv; ++i)
                    if (gl_find(parent, i) == r && nj[i] >= 0 && nd[i] < nbd) { nbd = nd[i]; nb = nj[i]; }
                if (nb < 0 || !s_gl_prev_st[nb].n) continue;
                st = s_gl_prev_st[nb];
                step[0] = (int)lround(st.v[0]);
                step[1] = (int)lround(st.v[1]);
                top = -1;
            }
            float gs[2], ge[2];
            gl_even(&st, step, gs, ge);
            for (int i = 0; i < nv; ++i) {
                if (gl_find(parent, i) != r) continue;
                s_gdx[vis[i]] = (int8_t)step[0];
                s_gdy[vis[i]] = (int8_t)step[1];
                s_gl_ok[vis[i]] = true;
                s_gsx[vis[i]] = gs[0]; s_gex[vis[i]] = ge[0];
                s_gsy[vis[i]] = gs[1]; s_gey[vis[i]] = ge[1];
                st_new[i] = st;
                s_gliding += step[0] || step[1];
            }
        }
    }
    s_gl_prev_n = 0;
    for (int i = 0; i < nv; ++i) {
        const uint8_t *o = oam + vis[i] * 4;
        s_gl_prev_st[s_gl_prev_n] = st_new[i];
        s_gl_prev[s_gl_prev_n++] = (GlSprite){ o[0], o[1], o[2], o[3] };
    }
}

static uint16_t sprite_pattern(const uint8_t *o, bool tall, uint16_t table, int row)
{
    return tall ? (uint16_t)(((o[1] & 1) ? 0x1000 : 0) + (o[1] & 0xFE) * 16 + (row >= 8 ? 16 : 0))
                : (uint16_t)(table + o[1] * 16);
}

/* Every sprite on rows [y0, y1), no 8-per-line limit, in s_slots order:
 * s_layer gets the top opaque sprite pixel's colour, s_layer_at 1 (in front
 * of the background) or 2 (behind it). */
static void sprite_layer_all(int y0, int y1)
{
    memset(s_layer_at + y0 * NES_W, 0, (size_t)(y1 - y0) * NES_W);
    const uint8_t *oam = cyc_render_oam();
    for (int py = y0; py < y1; ++py) {
        uint8_t mask = cyc_render_line_mask(py);
        if (!(mask & 0x10)) continue;
        bool tall = cyc_render_line_sprite16(py);
        int rows = tall ? 16 : 8;
        uint16_t table = cyc_render_line_sprite_table(py);
        uint8_t *at = s_layer_at + py * NES_W;
        uint32_t *col = s_layer + py * NES_W;
        for (int k = 0; k < s_nslots; ++k) {
            const uint8_t *o = oam + s_slots[k] * 4;
            int r = py - (o[0] + 1);
            if (r < 0 || r >= rows) continue;
            unsigned attr = o[2];
            int row = (attr & 0x80) ? rows - 1 - r : r;
            uint16_t pattern = sprite_pattern(o, tall, table, row);
            uint8_t lo = cyc_render_chr((uint16_t)(pattern + (row & 7)));
            uint8_t hi = cyc_render_chr((uint16_t)(pattern + (row & 7) + 8));
            if (!(lo | hi)) continue;
            for (int c = 0; c < 8; ++c) {
                int px = o[3] + c;
                if (px >= NES_W) break;
                if (at[px] || (px < 8 && !(mask & 0x04))) continue;
                int bit = (attr & 0x40) ? c : 7 - c;
                int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!v) continue;
                at[px] = (attr & 0x20) ? 2 : 1;
                col[px] = sprite_colour(s_slots[k], attr, v);
            }
        }
    }
}

/* The sprites the NES itself drew (first 8 per line in OAM order), taken
 * from the native picture: used when NoSpriteLimit is off. Coverage comes
 * from OAM, never from comparing colours. */
static void sprite_layer_native(const uint32_t *native, int y0, int y1)
{
    memset(s_layer_at + y0 * NES_W, 0, (size_t)(y1 - y0) * NES_W);
    const uint8_t *oam = cyc_render_oam();
    const uint8_t *bg_opaque = cyc_frame_bg_opaque();
    for (int py = y0; py < y1; ++py) {
        uint8_t mask = cyc_render_line_mask(py);
        if (!(mask & 0x10)) continue;
        bool tall = cyc_render_line_sprite16(py);
        int rows = tall ? 16 : 8, found = 0;
        uint16_t table = cyc_render_line_sprite_table(py);
        uint8_t *at = s_layer_at + py * NES_W;
        uint32_t *col = s_layer + py * NES_W;
        const uint8_t *opaque = bg_opaque + py * NES_W;
        for (int slot = 0; slot < 64 && found < 8; ++slot) {
            const uint8_t *o = oam + slot * 4;
            int r = py - (o[0] + 1);
            if (o[0] >= 0xEF || r < 0 || r >= rows) continue;
            ++found;
            unsigned attr = o[2];
            int row = (attr & 0x80) ? rows - 1 - r : r;
            uint16_t pattern = sprite_pattern(o, tall, table, row);
            uint8_t lo = cyc_render_chr((uint16_t)(pattern + (row & 7)));
            uint8_t hi = cyc_render_chr((uint16_t)(pattern + (row & 7) + 8));
            for (int c = 0; c < 8; ++c) {
                int px = o[3] + c;
                if (px >= NES_W) break;
                if (at[px] || (px < 8 && !(mask & 0x04))) continue;
                int bit = (attr & 0x40) ? c : 7 - c;
                int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!v) continue;
                if ((attr & 0x20) && opaque[px]) { at[px] = 3; continue; }   /* hidden: taken, not shown */
                at[px] = 1;
                col[px] = flash_touched(slot) ? sprite_colour(slot, attr, v) : native[py * NES_W + px];
            }
        }
        for (int x = 0; x < NES_W; ++x) if (at[x] == 3) at[x] = 0;
    }
}

/* Sprites on the busiest line (for the log: above 8 means the game flickers). */
static int busiest_line(void)
{
    const uint8_t *oam = cyc_render_oam();
    int most = 0;
    for (int py = 0; py < NES_H; ++py) {
        int rows = cyc_render_line_sprite16(py) ? 16 : 8, n = 0;
        for (int slot = 0; slot < 64; ++slot) {
            int r = py - (oam[slot * 4] + 1);
            if (oam[slot * 4] < 0xEF && r >= 0 && r < rows) ++n;
        }
        if (n > most) most = n;
    }
    return most;
}

/* ---- picture ---- */
static long s_prepared = -1;
static bool s_have_layers;

static void build_world(void);
static void rink_learn(void);

static void prepare(const uint32_t *native)
{
    s_prepared = s_frame;
    snapshot(native);
    s_have_layers = cyc_render_background(s_bg);
    if (!s_have_layers) return;
    sprite_order();
    if (s_smooth) build_world();
    if (s_unlimit) sprite_layer_all(0, NES_H);
    else sprite_layer_native(native, 0, NES_H);
    rink_learn();
}

static int floordiv(int a, int k) { return a >= 0 ? a / k : -((-a + k - 1) / k); }

/* ---- the eased camera (SmoothCamera) ----
 * Measured (scroll.log): the game's camera mostly stands still, then moves
 * in 1-7 px steps; on a shot down the ice it goes from +2 to -7 px a frame
 * at once, skips frames on the way (-7 0 -7 -7 0) and stops dead.
 *
 * The picture's camera follows the moving average of the game's camera over
 * the last N frames (which absorbs its steps and stutters) with a critically
 * damped spring of time constant T frames (no overshoot), integrated in
 * CAM_SUB steps a frame. The in-between pictures sample those steps, so its
 * speed changes smoothly within a frame, not in a jump at every NES frame.
 * tools/camsim/camsim.py measured the designs on scroll.log (5 minutes of
 * play) at 240 pictures a second:
 *                       lurch*   jolts/s   trails (99% / worst)
 *   old Softest (a=0.8)  3.41     4.07      -    / 66 px
 *   Calm    N=8  T=3     0.78     0.03     43   / 62 px
 *   Calmer  N=12 T=3     0.63     0        52   / 75 px
 *   Slowest N=12 T=4     0.53     0        60   / 87 px
 *   * 99.9th percentile speed change, px/frame per frame; a jolt is a
 *     picture-to-picture speed jump over 0.25 px/frame.
 * While it trails, the columns the game has already scrolled away are drawn
 * from the nametables (VRAM still holds them; the game only rewrites the
 * column 256 px ahead), so nothing extra is cropped. */
enum { CAM_CUT = 16, CAM_LAG_MAX = 96, CAM_SUB = 8, CAM_HIST = 16 };
static const int    CAM_N[] = { 0, 8, 12, 12 };      /* average over N frames, by SmoothCamera */
static const double CAM_T[] = { 0, 3, 3, 4 };        /* spring time constant, frames */
typedef struct {
    bool   have;
    double cam, x, v;                 /* the game's camera (unwrapped), the picture's, its speed */
    double hist[CAM_HIST];            /* the game's camera, last CAM_HIST frames */
    int    n, head;
    double sub[CAM_SUB + 1];          /* the picture's camera through this frame (sub[0]: its start) */
} CamFollow;
static CamFollow s_cam;

static bool wide_cam_range(int *lo, int *hi, int *cam_abs);
static void cam_frame(bool on, int dx)
{
    CamFollow *c = &s_cam;
    if (!on || !s_smooth || !c->have || dx > CAM_CUT || dx < -CAM_CUT) {
        memset(c, 0, sizeof(*c));     /* a cut, or no playfield: start again on the game's camera */
        c->have = on;
        return;
    }
    int level = clampi(s_smooth, 1, 3), N = CAM_N[level];
    double w = 1.0 / CAM_T[level], h = 1.0 / CAM_SUB;
    c->cam += dx;
    /* Wide view: the picture stops at the rink's ends. Clamping it there after
     * the spring stopped it dead (4-5 px a frame to 0 in one picture, and back
     * out at full speed). Instead the camera the spring eases toward stops
     * short of the ends, so it slows into them like any other stop. */
    double h_cam = c->cam;
    int lo, hi, abs_cam;
    if (wide_cam_range(&lo, &hi, &abs_cam)) {
        double base = abs_cam - c->cam;            /* this frame's absolute camera minus c->cam */
        if (h_cam + base < lo) h_cam = lo - base;
        if (h_cam + base > hi) h_cam = hi - base;
    }
    c->hist[c->head] = h_cam;
    c->head = (c->head + 1) % CAM_HIST;
    if (c->n < CAM_HIST) c->n++;
    int m = c->n < N ? c->n : N;
    double sum = 0;
    for (int k = 0; k < m; ++k) sum += c->hist[(c->head - 1 - k + CAM_HIST) % CAM_HIST];
    double target = sum / m;
    c->sub[0] = c->x;
    for (int k = 1; k <= CAM_SUB; ++k) {
        double acc = w * w * (target - c->x) - 2 * w * c->v;
        c->v += acc * h;
        c->x += c->v * h;
        c->sub[k] = c->x;
    }
    double e = c->cam - c->x, fix = 0;           /* safety only: never reached on scroll.log (87 px) */
    if (e > CAM_LAG_MAX) fix = e - CAM_LAG_MAX;
    if (e < -CAM_LAG_MAX) fix = e + CAM_LAG_MAX;
    if (fix) {
        c->x += fix;
        for (int k = 0; k <= CAM_SUB; ++k) c->sub[k] += fix;
    }
}

/* How far the picture's camera trails the game's at phase p of the frame. */
static double cam_shift(double p)
{
    if (!s_cam.have) return 0;
    double xd = s_cam.x;
    if (s_present_rate > 60) {
        double k = p * CAM_SUB;
        int k0 = (int)k;
        if (k0 > CAM_SUB - 1) k0 = CAM_SUB - 1;
        if (k0 < 0) k0 = 0;
        xd = s_cam.sub[k0] + (s_cam.sub[k0 + 1] - s_cam.sub[k0]) * (k - k0);
    }
    return s_cam.cam - xd;
}

/* The background of both nametables, 512 wide, for every line as the PPU
 * scrolled it (its Y and pattern table): columns off the native picture. */
static uint32_t s_world[NES_H * SCROLL_W];
static uint8_t  s_world_op[NES_H * SCROLL_W];

static void build_world(void)
{
    uint32_t univ = cyc_render_color(0);
    for (int py = 0; py < NES_H; ++py) {
        uint32_t *row = s_world + py * SCROLL_W;
        uint8_t *op = s_world_op + py * SCROLL_W;
        if (!(cyc_render_line_mask(py) & 0x08)) {
            for (int x = 0; x < SCROLL_W; ++x) { row[x] = univ; op[x] = 0; }
            continue;
        }
        int wy = cyc_render_line_scroll_y(py);
        int nty = wy >= 240 ? 2 : 0, yy = wy % 240, ty = yy >> 3, fine = yy & 7;
        uint16_t table = cyc_render_line_bg_table(py);
        for (int tx = 0; tx < 64; ++tx) {
            int cx = tx & 31;
            uint16_t base = (uint16_t)(0x2000 + (nty + (tx >> 5)) * 0x400);
            uint8_t tile = cyc_render_nametable((uint16_t)(base + ty * 32 + cx));
            uint8_t ab = cyc_render_nametable((uint16_t)(base + 0x3C0 + (ty >> 2) * 8 + (cx >> 2)));
            int pal = (ab >> (((ty & 2) << 1) | (cx & 2))) & 3;
            uint8_t lo = cyc_render_chr((uint16_t)(table + tile * 16 + fine));
            uint8_t hi = cyc_render_chr((uint16_t)(table + tile * 16 + fine + 8));
            for (int b = 0; b < 8; ++b) {
                int v = ((lo >> (7 - b)) & 1) | (((hi >> (7 - b)) & 1) << 1);
                row[tx * 8 + b] = v ? cyc_render_color(pal * 4 + v) : univ;
                op[tx * 8 + b] = (uint8_t)(v != 0);
            }
        }
    }
}

static uint32_t s_big[NES_W * SCALE_MAX * NES_H * SCALE_MAX];
static int s_col_native[NES_W * SCALE_MAX], s_col_bg[NES_W * SCALE_MAX];

static uint8_t s_big_op[NES_W * SCALE_MAX * NES_H * SCALE_MAX];   /* background opacity per output pixel */
static uint8_t s_taken[NES_W * SCALE_MAX * NES_H * SCALE_MAX];

/* Every sprite of the frame into the scaled picture over the background in
 * out, each at its player's glided position moved with the camera (fx, fy:
 * the camera's shift, native px), in s_slots order (the first to cover a
 * pixel decides it, even a sprite behind the background). */
static void glide_draw(uint32_t *out, const uint8_t *op, int ow, int oh, int k, Crop c, double fx, double fy, bool move)
{
    memset(s_taken, 0, (size_t)ow * (size_t)oh);
    const uint8_t *oam = s_snap_oam;
    for (int i = 0; i < s_nslots; ++i) {
        int slot = s_slots[i];
        const uint8_t *o = oam + slot * 4;
        int ytop = o[0] + 1;
        int ln = clampi(ytop, 0, NES_H - 1);
        if (!(s_snap_mask[ln] & 0x10)) continue;
        bool tall = s_snap_tall[ln];
        uint16_t table = s_snap_table[ln];
        int rows = tall ? 16 : 8;
        double gx = 0, gy = 0;
        if (move && s_gl_ok[slot]) {
            gx = s_gsx[slot] + (s_gex[slot] - s_gsx[slot]) * s_phase;
            gy = s_gsy[slot] + (s_gey[slot] - s_gsy[slot]) * s_phase;
        }
        int x0 = o[3] * k + (int)lround((fx + gx) * k) - c.left * k;
        int y0 = ytop * k + (int)lround((fy + gy) * k) - c.top * k;
        unsigned attr = o[2];
        for (int r = 0; r < rows; ++r) {
            int row = (attr & 0x80) ? rows - 1 - r : r;
            uint16_t pattern = sprite_pattern(o, tall, table, row);
            uint8_t lo = s_snap_chr[(pattern + (row & 7)) & 0x1FFF];
            uint8_t hi = s_snap_chr[(pattern + (row & 7) + 8) & 0x1FFF];
            if (!(lo | hi)) continue;
            for (int cc = 0; cc < 8; ++cc) {
                int bit = (attr & 0x40) ? cc : 7 - cc;
                int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                if (!v) continue;
                uint32_t colour = sprite_colour(slot, attr, v);
                for (int yy = y0 + r * k; yy < y0 + (r + 1) * k; ++yy) {
                    if (yy < 0 || yy >= oh) continue;
                    for (int xx = x0 + cc * k; xx < x0 + (cc + 1) * k; ++xx) {
                        if (xx < 0 || xx >= ow) continue;
                        size_t at = (size_t)yy * (size_t)ow + (size_t)xx;
                        if (s_taken[at]) continue;
                        s_taken[at] = 1;
                        if ((attr & 0x20) && op[at]) continue;
                        out[at] = colour;
                    }
                }
            }
        }
    }
}

static const uint32_t *present(void *ctx, int *width, int *height)
{
    (void)ctx;
    const uint32_t *native = s_snap_native;
    if (s_prepared != s_frame) {
        /* Not prepared at the frame's end (60 pictures a second): the
         * machine is idle now, so prepare from it. */
        int w, h;
        const uint32_t *live = cyc_render_present(&w, &h);
        if (!live || w != NES_W || h != NES_H) return NULL;
        prepare(live);
    }

    int k = s_scale;
    Crop c = s_crop;
    if (s_smooth) { c.top += s_margin; c.bottom += s_margin; }   /* vertical: the small smoother */
    bool pf = s_smooth && s_top >= 0;
    double fx = 0, fy = 0, fx0 = 0;
    if (pf) {
        fx = cam_shift(s_phase);
        fx0 = cam_shift(0);
        fy = s_smy.off - s_smy.vel * s_phase;
        fy = fy < -s_margin ? -s_margin : fy > s_margin ? s_margin : fy;
    }
    int kx = (int)lround(fx * k), ky = (int)lround(fy * k);
    bool glide = s_glide != GLIDE_OFF && s_present_rate > 60 && s_have_layers;
    /* Sprites one by one (moved with the camera, and gliding): */
    bool draw = s_have_layers && (glide || (pf && (kx || ky || lround(fx0 * k))));
    bool layers = s_have_layers && (kx || ky || s_unlimit || draw);
    if (!layers && k == 1 && !c.top && !c.bottom && !c.left && !c.right) {
        *width = NES_W;
        *height = NES_H;
        return s_snap_native;
    }

    int ow = (NES_W - c.left - c.right) * k, oh = (NES_H - c.top - c.bottom) * k;
    if (ow <= 0 || oh <= 0) return NULL;
    const uint8_t *opaque = s_snap_bgop;
    for (int x = 0; x < ow; ++x) {
        int gx = c.left * k + x;
        s_col_native[x] = gx / k;
        s_col_bg[x] = floordiv(gx - kx, k);              /* may fall off the native picture */
    }
    for (int y = 0; y < oh; ++y) {
        int gy = c.top * k + y, yn = gy / k;
        uint32_t *out = s_big + (size_t)y * (size_t)ow;
        if (!layers) {
            const uint32_t *row = native + yn * NES_W;
            for (int x = 0; x < ow; ++x) out[x] = row[s_col_native[x]];
            continue;
        }
        bool in_pf = pf && yn >= s_top && yn < s_bot;
        int by = in_pf ? clampi(floordiv(gy - ky, k), s_top, s_bot - 1) : yn;
        const uint32_t *bg = s_bg + by * NES_W;
        const uint8_t *op = opaque + by * NES_W;
        const uint32_t *wrow = s_world + by * SCROLL_W;
        const uint8_t *wop = s_world_op + by * SCROLL_W;
        int wx0 = s_snap_sx[by];
        const uint8_t *at = s_layer_at + yn * NES_W;
        const uint32_t *sc = s_layer + yn * NES_W;
        uint8_t *bo = s_big_op + (size_t)y * (size_t)ow;
        for (int x = 0; x < ow; ++x) {
            int bx = in_pf ? s_col_bg[x] : s_col_native[x];
            uint32_t px;
            uint8_t o;
            if (bx >= 0 && bx < NES_W) { px = bg[bx]; o = op[bx]; }
            else if (s_smooth) { int wx = (wx0 + bx) & (SCROLL_W - 1); px = wrow[wx]; o = wop[wx]; }
            else { int cx = clampi(bx, 0, NES_W - 1); px = bg[cx]; o = op[cx]; }
            if (draw) { out[x] = px; bo[x] = o; continue; }
            int sx = s_col_native[x];
            if (at[sx] == 1 || (at[sx] == 2 && !o)) px = sc[sx];
            out[x] = px;
        }
    }
    if (draw) glide_draw(s_big, s_big_op, ow, oh, k, c, pf ? (glide ? fx : fx0) : 0, pf ? fy : 0, glide);
    *width = ow;
    *height = oh;
    return s_big;
}

/* ---- GPU layers (cyc_host_extras.h present_layers) ----
 * ../BOS_GPU_layers_plan.txt step 2. Once a machine frame the CPU builds the
 * picture's pieces at NES size; for every picture (the frame's own and the
 * in-between ones) only their positions change, and the graphics card draws
 * them at fractional positions. Back to front, as the NES draws them:
 *   HUD     the rows outside the rink, fixed (s_bg as the frame drew it)
 *   PF      the rink, with LY_MX columns either side from the map memory
 *           (s_world) and a few rows above/below, moved by the eased camera
 *   S*      behind-the-background sprites, one layer per group that moves
 *           together (same glide), moved by the camera and the glide
 *   HUD/PF  again, only their opaque pixels (when any sprite is behind)
 *   S*      front sprites, same groups
 * "First to cover decides" (glide_draw) holds at the frame's own picture:
 * where an earlier sprite took a pixel, a later sprite in a layer drawn ABOVE
 * the earlier one's leaves that pixel out; one drawn below keeps it (no holes
 * when two players glide apart).
 * BOS_LAYER_CHECK=1: once a second the layers are composed on the CPU at
 * scale 1 and compared with present()'s own picture; differences are
 * printed and the first few dumped as PNGs (layer_check_*.png). */
#include "cyc_png.h"
enum { LY_MX = 128, LY_PF_W = NES_W + 2 * LY_MX, LY_PF_WMAX = NES_W + 2 * (128 + 104), LY_PF_HMAX = NES_H + 2 * (BOS_SMOOTH_MARGIN_MAX + 1),
       LY_MAXG = 48, LY_SPR_W = NES_W + 16, LY_SPR_H = NES_H + 16,
       LY_MASK_O = 32, LY_MASK_W = NES_W + 2 * LY_MASK_O, LY_MASK_H = NES_H + 2 * LY_MASK_O,
       LY_SLOT_HUD = 0, LY_SLOT_PF, LY_SLOT_HUD_OP, LY_SLOT_PF_OP, LY_SLOT_SPR };
typedef struct {
    bool behind, move;
    float gsx, gex, gsy, gey;  /* glide offset at phase 0 and 1, px (0 if not gliding) */
    int first;                 /* its first index in s_slots (lower = nearer the top) */
    int x0, y0, x1, y1;        /* bounding box, native px */
    int order;                 /* draw position among the sprite layers, 0 = bottom */
    int obj;                   /* wide view: the object (0..15) it draws, -1: OAM sprites */
    bool fixed;                /* screen-fixed (the clock): not moved by the camera */
} LyGroup;
static uint32_t s_ly_hud[NES_W * NES_H], s_ly_hud_op[NES_W * NES_H];
static uint32_t s_ly_pf[LY_PF_WMAX * LY_PF_HMAX], s_ly_pf_op[LY_PF_WMAX * LY_PF_HMAX];
static int      s_ly_pf_w = LY_PF_W, s_ly_mx = LY_MX;    /* the rink texture's width and left margin */
static uint32_t s_ly_spr[LY_MAXG][LY_SPR_W * LY_SPR_H];
static int8_t   s_ly_own[LY_MASK_W * LY_MASK_H];
static LyGroup  s_ly_g[LY_MAXG];
static int      s_ly_ng, s_ly_draw[LY_MAXG];      /* group indices, bottom first */
static int      s_ly_pf_h, s_ly_pf_m, s_ly_nbehind;
static bool     s_ly_ok;                           /* built and usable this frame */
static long     s_ly_built = -2;
static int      s_ly_built_margin = -1;
static uint64_t s_ly_ver;

static bool ly_glide(void) { return s_glide != GLIDE_OFF && s_present_rate > 60 && s_have_layers; }

/* Every opaque pixel of the slot's sprite, at native position (x0+c, y0+r). */
typedef void (*LyPixel)(void *u, int x, int y, uint32_t colour);
static bool ly_sprite(int slot, int *x0, int *y0, int *rows, bool *behind)
{
    const uint8_t *o = s_snap_oam + slot * 4;
    int ytop = o[0] + 1;
    if (ytop >= NES_H) return false;
    int ln = clampi(ytop, 0, NES_H - 1);
    if (!(s_snap_mask[ln] & 0x10)) return false;
    *x0 = o[3];
    *y0 = ytop;
    *rows = s_snap_tall[ln] ? 16 : 8;
    *behind = (o[2] & 0x20) != 0;
    return true;
}

static void ly_sprite_pixels(int slot, LyPixel fn, void *u)
{
    const uint8_t *o = s_snap_oam + slot * 4;
    int ytop = o[0] + 1, ln = clampi(ytop, 0, NES_H - 1);
    bool tall = s_snap_tall[ln];
    uint16_t table = s_snap_table[ln];
    int rows = tall ? 16 : 8;
    unsigned attr = o[2];
    for (int r = 0; r < rows; ++r) {
        int row = (attr & 0x80) ? rows - 1 - r : r;
        uint16_t pattern = sprite_pattern(o, tall, table, row);
        uint8_t lo = s_snap_chr[(pattern + (row & 7)) & 0x1FFF];
        uint8_t hi = s_snap_chr[(pattern + (row & 7) + 8) & 0x1FFF];
        if (!(lo | hi)) continue;
        for (int cc = 0; cc < 8; ++cc) {
            int bit = (attr & 0x40) ? cc : 7 - cc;
            int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
            if (v) fn(u, o[3] + cc, ytop + r, sprite_colour(slot, attr, v) | 0xFF000000u);
        }
    }
}

typedef struct { int g, mdx, mdy; } LyDraw;
static void ly_put(void *u, int x, int y, uint32_t colour)
{
    const LyDraw *d = (const LyDraw *)u;
    const LyGroup *g = &s_ly_g[d->g];
    uint32_t *dst = &s_ly_spr[d->g][(y - g->y0) * LY_SPR_W + (x - g->x0)];
    int mx = x + d->mdx + LY_MASK_O, my = y + d->mdy + LY_MASK_O;
    if (mx < 0 || my < 0 || mx >= LY_MASK_W || my >= LY_MASK_H) {   /* off the mask: within its group only */
        if (!*dst) *dst = colour;
        return;
    }
    int8_t *own = &s_ly_own[my * LY_MASK_W + mx];
    if (*own < 0) { *own = (int8_t)d->g; *dst = colour; return; }
    if (*own == d->g) return;                                  /* an earlier piece of the same group */
    if (g->order > s_ly_g[*own].order) return;                 /* would cover the earlier sprite */
    if (!*dst) *dst = colour;                                  /* under it: kept for gliding apart */
}

/* ---- Wide view (WideView: extra rink each side, native px) ----
 * The NES shows 256 of the rink's ~824 px. In wide view the picture is
 * 256 + 2 * s_wide wide, centred on the game's own view; the extra rink comes
 * from a memory of every rink column seen so far (unseen ones: the mirrored
 * side, the rink being symmetric), and every object is drawn by a copy of the
 * game's own sprite builder from its object table, so players off the NES
 * screen are drawn too. Measured in ../BOS_wide notes (notes.txt, tools/wideview):
 *   camera X $41:$40 and Y $42 (previous frame's = the scroll drawn now)
 *   objects n = 0..15: sprite id $0300+n, screen y $0312+n, screen x $0324+n,
 *     flags $0336+n; n = 1..13 (objects 0..12: 10 skaters, goalies, puck) also
 *     X $03A7+n / $03B4+n (lo/hi), Y $03CE+n, action $049E+n, direction $038D+n,
 *     anim step $041C+n. The game clears the id of an off-screen object.
 *   builder: bank 0 $81B2 with the pointer table at bank 0 $8316;
 *   pose: bank 7 $DE1E (tables $DF39 $DF79 $E02D-$E030 $E048); 93% of skater
 *   poses recomputed exactly, the rest are special poses (faceoff stance). */
#include "hw_internal.h"
/* RINK_MIRROR: the rink is symmetric about column 415.5 (centre line 414-417;
 * 81/750, 131/700, 218/613, 298/533 pair up), so X mirrors to 831 - X.
 * RINK_END: the camera reaches 568, so the rink ends at 568 + 256. */
enum { WIDE_MAX = 128, OB_N = 16, RINK_W = 1024, RINK_H = 480, RINK_MIRROR = 831, RINK_END = 824 };
typedef struct {
    uint8_t id, sy, sx, flags, act, dir, anim;
    bool pos;                    /* rink position known (n = 0, 1..13, 14, 15) */
    bool active;                 /* n = 0, the puck: in play ($91), so drawn off screen too */
    int X, Y;
} BosObj;
static int      s_wide_saved = 64, s_wide = 64;      /* default: Wide */
static BosObj   s_ob_now[OB_N], s_ob_draw[OB_N];
static bool     s_ob_have_now, s_ob_have_draw;
static int      s_cam_now, s_cam_draw, s_camy_now, s_camy_draw, s_mode_now, s_mode_draw;
static int      s_state_now, s_state_draw;           /* $18: 5 while a match is on (0-2 the title loop, 3-4 menus) */
static bool     s_ly_wide_on;
static bool     s_stretch_on;                     /* this frame's picture is stretched (full widescreen) */
static int      s_stretch_wait;
enum { LY_STALE_OAM = 12 };                        /* this many unclaimed NES sprites: OAM out of step */
static int      s_ly_leftover;                    /* test: OAM sprites not claimed by an object (not the clock) */
/* BOS_FLICKER_LOG=FILE: what each frame drew, compared with the frame before:
 * objects that vanish or come back, objects whose drawn position does not
 * continue from the previous frame, the wide rink switching on or off, and
 * frames that fell back to the CPU picture. */
typedef struct { bool drawn, wide, fallback; float x0, x1, y0, y1; uint8_t id; int src; } FlRec;
static FlRec    s_fk_now[OB_N + 1], s_fk_prev[OB_N + 1];   /* [OB_N]: the frame itself */
static int      s_fk_gone[OB_N];
static FILE    *s_fk_log;                     /* the layers were built with the wide rink */
static bool     s_rink_loaded;
static long     s_rink_new;                       /* columns learned since the last save */
static uint8_t  s_ob_last_id[OB_N];
static GlState  s_ob_gl[OB_N];
static float    s_ob_gs[OB_N][2], s_ob_ge[OB_N][2];
static uint8_t  s_ob_age[OB_N];
static uint32_t s_rink[RINK_H * RINK_W];
static uint8_t  s_rink_st[RINK_H * RINK_W];       /* 0 unseen, 1 transparent, 2 opaque */

static uint8_t prg(int bank, uint16_t addr)
{
    uint32_t off = (uint32_t)bank * 0x4000u + (addr & 0x3FFFu);
    return off < hw_cart.prg_len ? hw_cart.prg[off] : 0;
}

static void wide_reset(void)
{
    memset(s_rink_st, 0, sizeof(s_rink_st));
    memset(s_ob_gl, 0, sizeof(s_ob_gl));
    memset(s_ob_gs, 0, sizeof(s_ob_gs));
    memset(s_ob_ge, 0, sizeof(s_ob_ge));
    memset(s_ob_last_id, 0, sizeof(s_ob_last_id));
    s_ob_have_now = s_ob_have_draw = false;
    s_rink_loaded = false;
    s_rink_new = 0;
}

/* The rink memory is kept between runs, so the whole rink is known from the
 * first faceoff once it has been seen in any game:
 * $XDG_DATA_HOME (else ~/.local/share)/BOSRecomp/rink.bin. */
enum { RINK_ROWS_SAVED = 320, RINK_CHECK_MIN = 4000 };
static bool rink_path(char *out, size_t n)
{
    const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(out, n, "%s/BOSRecomp", x);
    else if (h && *h) snprintf(out, n, "%s/.local/share/BOSRecomp", h);
    else return false;
    return true;
}
static void rink_load(void)
{
    s_rink_loaded = true;
    char dir[512], path[600];
    if (!rink_path(dir, sizeof dir)) return;
    snprintf(path, sizeof path, "%s/rink.bin", dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char magic[8];
    if (fread(magic, 1, 8, f) == 8 && !memcmp(magic, "BOSRINK2", 8) &&
        fread(s_rink_st, 1, RINK_ROWS_SAVED * RINK_W, f) == (size_t)RINK_ROWS_SAVED * RINK_W &&
        fread(s_rink, 4, RINK_ROWS_SAVED * RINK_W, f) == (size_t)RINK_ROWS_SAVED * RINK_W) {
        fprintf(stderr, "[bos wide] rink memory loaded from %s\n", path);
    } else {
        memset(s_rink_st, 0, sizeof(s_rink_st));
    }
    fclose(f);
}
static void rink_save(void)
{
    char dir[512], path[600], tmp[620];
    if (!rink_path(dir, sizeof dir)) return;
    char part[512];
    for (size_t i = 1; dir[i] && i < sizeof part; ++i)      /* mkdir -p */
        if (dir[i] == '/') { memcpy(part, dir, i); part[i] = 0; mkdir(part, 0755); }
    mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/rink.bin", dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    bool ok = fwrite("BOSRINK2", 1, 8, f) == 8 &&
              fwrite(s_rink_st, 1, RINK_ROWS_SAVED * RINK_W, f) == (size_t)RINK_ROWS_SAVED * RINK_W &&
              fwrite(s_rink, 4, RINK_ROWS_SAVED * RINK_W, f) == (size_t)RINK_ROWS_SAVED * RINK_W;
    if (fclose(f) != 0) ok = false;
    if (ok) rename(tmp, path);
    else remove(tmp);
}

/* bank 7 $DE1E: the pose the game would give object (0..12) o now. */
static uint8_t ob_pose(const BosObj *b)
{
    uint8_t act = b->act, d = b->dir, an = b->anim;
    if (act && act < 0x0B) {
        if (act >= 9) return prg(7, (uint16_t)(0xE048 + act));
        int y4 = act * 4, Y = (d * 4 + prg(7, (uint16_t)(0xE030 + y4))) & 0xFF;
        return prg(7, (uint16_t)(0xDF79 + ((Y | an) & 0xFF)));
    }
    uint8_t base = prg(7, (uint16_t)(0xDF39 + (((d * 8) | an) & 0xFF)));
    if (act < 0x0B) return base;
    return (uint8_t)(base + (act >= 0x0C ? 0x0F : 0x5F));
}

/* The frame's end: the object table as the next frame will draw it. The
 * frame just drawn used the previous one (s_ob_draw). */
static void wide_frame(void)
{
    const uint8_t *r = cyc_cpu_ram();
    if (!r) return;
    BosObj prev[OB_N];
    bool had = s_ob_have_draw;
    memcpy(prev, s_ob_draw, sizeof(prev));
    memcpy(s_ob_draw, s_ob_now, sizeof(s_ob_draw));
    s_ob_have_draw = s_ob_have_now;
    s_cam_draw = s_cam_now;
    s_camy_draw = s_camy_now;
    s_mode_draw = s_mode_now;
    s_state_draw = s_state_now;
    s_state_now = r[0x18];
    s_cam_now = r[0x40] | r[0x41] << 8;
    s_camy_now = r[0x42];
    s_mode_now = r[0x30];
    for (int n = 0; n < OB_N; ++n) {
        BosObj *b = &s_ob_now[n];
        b->id = r[0x300 + n]; b->sy = r[0x312 + n]; b->sx = r[0x324 + n]; b->flags = r[0x336 + n];
        b->pos = true;
        b->active = false;
        if (n >= 1 && n <= 13) {
            b->X = r[0x3A7 + n] | r[0x3B4 + n] << 8;
            b->Y = r[0x3CE + n];
            b->act = r[0x49E + n]; b->dir = r[0x38D + n]; b->anim = r[0x41C + n];
        } else if (n == 0) {
            /* the puck: bank 7 $E71B, X $97:$96, Y $99, in play while $91 != 0 */
            b->X = r[0x96] | r[0x97] << 8;
            b->Y = r[0x99];
            b->active = r[0x91] != 0;
        } else {
            /* n = 14, 15 (tile $04): bank 0 $954B, X $059A:$0598 + k, Y $059E + k */
            int k = n - 14;
            b->X = r[0x598 + k] | r[0x59A + k] << 8;
            b->Y = r[0x59E + k];
        }
    }
    s_ob_have_now = true;
    /* the drawn frame's objects: last ids, flash age, even glide from their rink movement */
    for (int n = 0; n < OB_N; ++n) {
        const BosObj *b = &s_ob_draw[n], *p = &prev[n];
        if (b->id) s_ob_last_id[n] = b->id;
        bool flash = n >= 1 && n <= 10 && b->id && (b->flags & 3) == 3;
        s_ob_age[n] = flash ? 0 : s_ob_age[n] < 255 ? (uint8_t)(s_ob_age[n] + 1) : 255;
        int step[2] = { 0, 0 };
        bool ok = had && s_ob_have_draw && b->pos && p->pos;
        if (ok) {
            step[0] = b->X - p->X;
            step[1] = (int)(int8_t)(uint8_t)(b->Y - p->Y);
            if (abs(step[0]) > GL_PUCK_REACH || abs(step[1]) > GL_PUCK_REACH) ok = false;   /* a jump: start again */
        }
        if (!ok) {
            memset(&s_ob_gl[n], 0, sizeof(s_ob_gl[n]));
            s_ob_gs[n][0] = s_ob_gs[n][1] = s_ob_ge[n][0] = s_ob_ge[n][1] = 0;
            continue;
        }
        gl_even(&s_ob_gl[n], step, s_ob_gs[n], s_ob_ge[n]);
    }
}

/* The rink memory: the frame's own background (columns 8..255, as drawn) at
 * its absolute rink position. Only on the rink (camera in range, the whole
 * screen one scrolling playfield). */
/* $30 is the game's mode: 0 title, 1 menus, 2 the teams skate out of the
 * tunnel (camera scrolls down from Y 0), 3 team intro, 4 one frame before a
 * faceoff, then per faceoff 5, 6, 7 (play), 8, 9 (the scoreboard between
 * goals: drawn as background, never learned); at a period's end 10 (camera
 * back to centre ice), 11 (empty rink, then the period score panel), 12
 * (players skate back in); a tie ends in 13 (the shootout), 14 (the winners
 * celebrate, then the colours fade out), 15 (the title screen, with $30 still
 * 15: never wide); 19 the end. The title loop reuses modes 0-5 with $18 = 0-2
 * ($18 = 5 throughout a match). Wide view covers 2..14 while $18 = 5 so the picture never
 * drops back to the narrow one between periods, at the start or at the end. */
static bool wide_on_rink(void)
{
    /* $30 alone is not enough: the title screen waits in mode 5 too ($18 = 0/1). */
    bool mode = s_state_draw == 5 && s_mode_draw >= 1 && s_mode_draw <= 14;   /* 1: the rink fading in */
    return mode && s_ob_have_draw && s_top == 0 && s_bot == NES_H && s_cam_draw <= RINK_W - NES_W && s_camy_draw < 64;
}
/* Mode 9 (the scoreboard between goals) sits at centre ice: its sides come
 * from the rink memory, but it is never learned and has no players. */
/* Where the game's camera may go for the wide picture to stay on the rink
 * (columns 0 .. RINK_END): the eased camera's target is kept inside. Uses the
 * camera this frame drew with (s_cam_now, before wide_frame() moves it on). */
static bool wide_cam_range(int *lo, int *hi, int *cam_abs)
{
    if (s_wide <= 0 || !s_ob_have_now || s_state_now != 5 || s_mode_now < 1 || s_mode_now > 14 || s_cam_now > RINK_W - NES_W)
        return false;
    *lo = s_wide;
    *hi = RINK_END - NES_W - s_wide;
    *cam_abs = s_cam_now;
    return true;
}
/* Mode 11 (the period score panel) likewise: the players are off the ice. */
static bool wide_objects(void) { return wide_on_rink() && s_mode_draw != 9 && s_mode_draw != 11; }

/* The rink's background palette in play (palette RAM $3F00-$3F0F), the same in
 * every match whatever the teams (measured on the route and the user's games),
 * so the sides can follow the very first fade-in of a session. */
static const uint8_t BOS_RINK_PAL[16] = { 0x10, 0x06, 0x01, 0x0F, 0x10, 0x01, 0x28, 0x0F,
                                          0x10, 0x06, 0x00, 0x0F, 0x10, 0x1A, 0x17, 0x0F };
static uint32_t s_rink_pal[16];                   /* those as colours (rink_colour) */
static bool     s_rink_pal_ok;
static void rink_learn(void)
{
    if (!s_wide || !wide_on_rink() || s_mode_draw < 5 || s_mode_draw > 8) return;   /* only in play: not the intro, tunnel or score screens */
    if (!s_rink_loaded) rink_load();
    /* A frame that is not the rink (the title screen once got learned while
     * $30 still said "in play", and stayed in rink.bin): if a quarter or more
     * of the pixels already known differ, learn nothing from this frame. */
    long known = 0, differ = 0;
    for (int y = 8; y < NES_H - 8; ++y) {
        int wy = s_snap_wy[y];
        if (wy < 0 || wy >= RINK_H) continue;
        int d = (s_snap_sx[y] - s_cam_draw) & (SCROLL_W - 1);
        if (d >= SCROLL_W / 2) d -= SCROLL_W;
        int A = s_cam_draw + d;
        for (int x = 8; x < NES_W; ++x) {
            int X = A + x;
            if (X < 0 || X >= RINK_W || !s_rink_st[wy * RINK_W + X]) continue;
            known++;
            if ((s_rink[wy * RINK_W + X] & 0xFFFFFFu) != (s_bg[y * NES_W + x] & 0xFFFFFFu)) differ++;
        }
    }
    if (getenv("BOS_RINK_CHECK_LOG") && s_frame % 120 == 0) fprintf(stderr, "[rink check] %ld cam %d known %ld differ %ld\n", s_frame, s_cam_draw, known, differ);
    if (known >= RINK_CHECK_MIN && differ * 4 >= known) {
        if (s_fk_log) fprintf(s_fk_log, "%ld rink NOT learned: %ld of %ld known pixels differ (mode %d)\n",
                              s_frame, differ, known, s_mode_draw);
        return;
    }
    for (int y = 8; y < NES_H - 8; ++y) {     /* not the overscan lines: the game repaints rows there while scrolling */
        int wy = s_snap_wy[y];
        if (wy < 0 || wy >= RINK_H) continue;
        int d = (s_snap_sx[y] - s_cam_draw) & (SCROLL_W - 1);
        if (d >= SCROLL_W / 2) d -= SCROLL_W;
        int A = s_cam_draw + d;
        for (int x = 8; x < NES_W; ++x) {
            int X = A + x;
            if (X < 0 || X >= RINK_W) continue;
            if (!s_rink_st[wy * RINK_W + X] && wy < RINK_ROWS_SAVED) s_rink_new++;
            s_rink[wy * RINK_W + X] = s_bg[y * NES_W + x] | 0xFF000000u;
            s_rink_st[wy * RINK_W + X] = s_snap_bgop[y * NES_W + x] ? 2 : 1;
        }
    }
    if (s_rink_new && s_frame % 600 == 0) {
        if (getenv("BOS_RINK_SAVE_LOG")) fprintf(stderr, "[bos wide] frame %ld: saving the rink (%ld new pixels)\n", s_frame, s_rink_new);
        rink_save(); s_rink_new = 0;
    }
    static int dump = -1;
    if (dump < 0) { const char *e = getenv("BOS_RINK_DUMP"); dump = e && e[0] == '1'; }
    if (dump && s_frame % 600 == 0) {
        static uint32_t img[RINK_H * RINK_W];
        for (int i = 0; i < RINK_H * RINK_W; ++i) img[i] = s_rink_st[i] ? s_rink[i] : 0xFFFF00FFu;
        cyc_write_png("rink_memory.png", img, RINK_W, RINK_H);
    }
}

/* The rink memory holds colours as the background palette has them in play
 * (BOS_RINK_PAL). When the game changes that palette (the fade at the end of a
 * match), the sides follow: a remembered colour is drawn as the current
 * colour of the palette entry it came from. */
static uint32_t rink_colour(uint32_t c)
{
    if (!s_rink_pal_ok) {
        for (int j = 0; j < 16; ++j) s_rink_pal[j] = cyc_render_color_value(BOS_RINK_PAL[j]);
        s_rink_pal_ok = true;
    }
    for (int j = 0; j < 16; ++j)
        if ((s_rink_pal[j] & 0xFFFFFFu) == (c & 0xFFFFFFu)) return s_snap_col[j] | 0xFF000000u;
    return c;
}

/* The rink at world row wy, absolute column X: seen, else mirrored, else the backdrop. */
static uint32_t rink_px(int wy, int X, uint8_t *opaque)
{
    if (wy >= 0 && wy < RINK_H) {
        if (X >= 0 && X < RINK_W && s_rink_st[wy * RINK_W + X]) {
            *opaque = s_rink_st[wy * RINK_W + X] == 2;
            return rink_colour(s_rink[wy * RINK_W + X]);
        }
        int M = RINK_MIRROR - X;
        if (M >= 0 && M < RINK_W && s_rink_st[wy * RINK_W + M]) {
            *opaque = s_rink_st[wy * RINK_W + M] == 2;
            return rink_colour(s_rink[wy * RINK_W + M]);
        }
    }
    *opaque = 0;
    return s_snap_col[0] | 0xFF000000u;
}

/* One object's colour: the steady glow / soft flash rules of sprite_colour,
 * by object (n) instead of OAM slot. */
static uint32_t ob_colour(int n, int pal, bool team, int v)
{
    uint32_t c = s_snap_col[16 + pal * 4 + v];
    bool touched = s_soft && n >= 1 && n <= 10 && team &&
                   ((s_soft == SOFT_PULSE || s_soft == SOFT_STEADY) ? s_ob_age[n] <= FLASH_HOLD : pal == 3);
    if (!touched) return c;
    int ownp = pal == 3 ? (n - 1) & 1 : pal;
    uint32_t own = s_snap_col[16 + ownp * 4 + v];
    uint32_t flash = s_tint ? TINTS[s_tint] : s_snap_col[16 + 3 * 4 + v];
    if (s_soft == SOFT_NONE) return own;
    if (s_soft == SOFT_SOFT) return mix(own, flash, FLASH_SOFT_PERCENT);
    if (s_soft == SOFT_STEADY) return mix(own, flash, STEADY_PERCENT);
    return mix(own, flash, pulse_percent());
}

/* bank 0 $81B2: object n's pieces at screen (sx, sy), x NOT clipped (wide).
 * clip: drop pieces outside 0..255 as the game does (to find its own OAM). */
typedef struct { int y, x; uint8_t tile, attr; bool team; } ObPiece;
static int ob_pieces(uint8_t id, uint8_t flags, int sy, int sx, bool clip, ObPiece *out, int max)
{
    uint16_t p = (uint16_t)(prg(0, (uint16_t)(0x8316 + id * 2)) | prg(0, (uint16_t)(0x8317 + id * 2)) << 8);
    if (p < 0x8000 || p >= 0xC000) return 0;
    int n = prg(0, p), k = 0;
    uint8_t b0b = flags & 0x60;
    bool hflip = (flags & 0x40) != 0;
    for (int i = 0; i < n && k < max; ++i) {
        uint16_t q = (uint16_t)(p + 1 + i * 4);
        int dy = prg(0, q), tile = prg(0, (uint16_t)(q + 1)), a = prg(0, (uint16_t)(q + 2)), dx = prg(0, (uint16_t)(q + 3));
        bool team = true;
        uint8_t attr;
        if ((a & 0x80) && (a & 0x04)) { attr = (uint8_t)((a & 0x7F) ^ b0b); team = false; }
        else attr = (uint8_t)(a ^ flags);
        attr &= 0xE3;                       /* the PPU keeps no bits 2-4 (the game writes 6, OAM holds 2) */
        if (hflip) dx = (~dx + 0xF8 + 1) & 0xFF;
        int x = dx & 0x80 ? sx + dx - 256 : sx + dx;
        if (clip && (x < 0 || x > 255)) continue;
        out[k++] = (ObPiece){ (dy + sy) & 0xFF, x, (uint8_t)tile, attr, team };
    }
    return k;
}

/* Which OAM slots of the drawn frame are the objects' own (drawn instead by
 * the object layers in wide view): those equal to a piece the game built. */
static bool s_ob_oam_used[64];
static void wide_mark_oam(void)
{
    memset(s_ob_oam_used, 0, sizeof(s_ob_oam_used));
    ObPiece pc[64];
    for (int n = 0; n < OB_N; ++n) {
        const BosObj *b = &s_ob_draw[n];
        if (!b->id) continue;
        int k = ob_pieces(b->id, b->flags, b->sy, b->sx, true, pc, 64);
        for (int i = 0; i < k; ++i)
            for (int s = 0; s < 64; ++s) {
                const uint8_t *o = s_snap_oam + s * 4;
                if (o[0] == pc[i].y && o[1] == pc[i].tile && o[2] == pc[i].attr && o[3] == pc[i].x) { s_ob_oam_used[s] = true; break; }
            }
    }
}

/* Object n's id and screen position for the drawn frame (wide view); false: not drawn. */
static bool ob_place(int n, uint8_t *id, uint8_t *flags, int *sx, int *sy)
{
    const BosObj *b = &s_ob_draw[n];
    uint8_t i = b->id, f = b->flags;
    if (b->pos) {
        *sx = b->X - s_cam_draw;
        *sy = (b->Y - s_camy_draw) & 0xFF;
        if (!i) {                                   /* no id from the game */
            /* Well inside the NES screen, an object without an id is one the
             * game draws its own way or hides (the referee's puck-drop pose
             * at a faceoff): drawing its last pose too showed it twice. */
            if (*sx >= 8 && *sx <= NES_W - 8) return false;
            if (n >= 1 && n <= 10) {
                i = ob_pose(b);
                f = (uint8_t)((f & ~3) | ((n - 1) & 1));            /* team colours off screen */
            } else if (n >= 11 && n <= 13) i = s_ob_last_id[n];     /* goalies: their last pose */
            else if (n == 0 && b->active) i = s_ob_last_id[0];      /* the puck in play */
            else return false;
        }
    } else {
        if (!i) return false;
        *sx = b->sx;
        *sy = b->sy;
    }
    if (!i || *sx < -s_wide - 40 || *sx > NES_W + s_wide + 40) return false;
    *id = i;
    *flags = f;
    return true;
}

static bool ly_build(void)
{
    s_ly_ok = false;
    /* Wide view draws every object itself, so it never uses the NES's own
     * 8-per-line sprites: it works whatever No sprite flicker says. */
    if (!s_have_layers || (!s_unlimit && !s_wide)) return false;
    s_ly_ver++;
    /* HUD: the frame's own background, and its opaque pixels. */
    for (int i = 0; i < NES_W * NES_H; ++i) {
        uint32_t c = s_bg[i] | 0xFF000000u;
        s_ly_hud[i] = c;
        s_ly_hud_op[i] = s_snap_bgop[i] ? c : 0;
    }
    /* The rink: native columns -LY_MX .. NES_W + LY_MX, rows s_top - m .. s_bot + m
     * (edge rows repeated, as present() clamps them). */
    s_ly_pf_h = 0;
    bool wide = s_wide > 0 && wide_on_rink();
    if (wide && !s_rink_loaded) rink_load();
    s_ly_wide_on = wide;
    s_ly_mx = s_wide > 0 ? s_wide + 104 : LY_MX;           /* the eased camera trails up to 96 px */
    s_ly_pf_w = NES_W + 2 * s_ly_mx;
    if (s_smooth && s_top >= 0) {
        int m = s_margin + 1;
        s_ly_pf_m = m;
        s_ly_pf_h = s_bot - s_top + 2 * m;
        for (int ty = 0; ty < s_ly_pf_h; ++ty) {
            int by = clampi(s_top - m + ty, s_top, s_bot - 1);
            const uint32_t *bg = s_bg + by * NES_W;
            const uint8_t *op = s_snap_bgop + by * NES_W;
            const uint32_t *wrow = s_world + by * SCROLL_W;
            const uint8_t *wop = s_world_op + by * SCROLL_W;
            int wx0 = s_snap_sx[by];
            int dA = (wx0 - s_cam_draw) & (SCROLL_W - 1);
            if (dA >= SCROLL_W / 2) dA -= SCROLL_W;
            int A = s_cam_draw + dA;                            /* the line's absolute rink column 0 */
            /* A line the game blanked (the black wipe at the end of a match
             * closes from the top and bottom): its wide sides are black too. */
            bool blank = wide;
            for (int x = 8; blank && x < NES_W; ++x) if (bg[x] & 0xFFFFFFu) blank = false;
            uint32_t *full = s_ly_pf + ty * s_ly_pf_w, *opq = s_ly_pf_op + ty * s_ly_pf_w;
            for (int tx = 0; tx < s_ly_pf_w; ++tx) {
                int bx = tx - s_ly_mx;
                uint32_t px; uint8_t o;
                if (bx >= 0 && bx < NES_W) { px = bg[bx]; o = op[bx]; }
                else if (blank) { px = 0xFF000000u; o = 0; }
                else if (wide) px = rink_px(s_snap_wy[by], A + bx, &o);
                else if (s_wide) { px = 0xFF000000u; o = 0; }   /* wide view off the rink (fights, menus): black sides */
                else { int wx = (wx0 + bx) & (SCROLL_W - 1); px = wrow[wx]; o = wop[wx]; }
                full[tx] = px | 0xFF000000u;
                opq[tx] = o ? full[tx] : 0;
            }
        }
    }
    /* Sprite groups: same priority and the same glide. */
    bool glide = ly_glide();
    int gof[64];
    s_ly_ng = 0;
    s_ly_nbehind = 0;
    s_ly_leftover = 0;
    bool wobj = wide && wide_objects();
    bool stale = false;
    if (wobj) {
        wide_mark_oam();
        /* A frame whose NES sprites and object table are out of step (a busy
         * frame: dozens of sprites match no object) would show every player
         * twice for 1/60 s. Then the objects alone are drawn (and the clock). */
        int left = 0;
        for (int sl = 0; sl < 64; ++sl) {
            const uint8_t *o = s_snap_oam + sl * 4;
            if (o[0] < 0xEF && !s_ob_oam_used[sl] && !((o[2] & 3) == 3 && o[0] < 40)) left++;
        }
        stale = left >= LY_STALE_OAM;
    }
    for (int i = 0; i < s_nslots; ++i) {
        int slot = s_slots[i], x0, y0, rows;
        bool behind;
        gof[i] = -1;
        if (wobj && s_ob_oam_used[slot]) continue;              /* drawn with its object */
        if (stale && !((s_snap_oam[slot * 4 + 2] & 3) == 3 && s_snap_oam[slot * 4] < 40)) continue;
        if (!ly_sprite(slot, &x0, &y0, &rows, &behind)) continue;
        if (wobj && !((s_snap_oam[slot * 4 + 2] & 3) == 3 && s_snap_oam[slot * 4] < 40)) s_ly_leftover++;
        /* the clock: palette 3 digits ($E0-$FF, or $00) near the top of the screen */
        const uint8_t *so = s_snap_oam + slot * 4;
        bool fixed = (so[2] & 3) == 3 && (so[1] >= 0xE0 || so[1] == 0x00) && so[0] < 40;
        bool mv = glide && s_gl_ok[slot] && !fixed;
        float gsx = mv ? s_gsx[slot] : 0, gex = mv ? s_gex[slot] : 0;
        float gsy = mv ? s_gsy[slot] : 0, gey = mv ? s_gey[slot] : 0;
        mv = gsx || gex || gsy || gey;
        int g = 0;
        while (g < s_ly_ng && !(s_ly_g[g].behind == behind && s_ly_g[g].gsx == gsx && s_ly_g[g].gex == gex &&
                                s_ly_g[g].gsy == gsy && s_ly_g[g].gey == gey && s_ly_g[g].fixed == fixed &&
                                s_ly_g[g].obj < 0)) ++g;
        if (g == s_ly_ng) {
            if (s_ly_ng == LY_MAXG) return false;
            s_ly_g[g] = (LyGroup){ behind, mv, gsx, gex, gsy, gey, i, x0, y0, x0 + 8, y0 + rows, 0, -1, fixed };
            s_ly_ng++;
            s_ly_nbehind += behind;
        } else {
            LyGroup *G = &s_ly_g[g];
            if (x0 < G->x0) G->x0 = x0;
            if (y0 < G->y0) G->y0 = y0;
            if (x0 + 8 > G->x1) G->x1 = x0 + 8;
            if (y0 + rows > G->y1) G->y1 = y0 + rows;
        }
        gof[i] = g;
    }
    /* Wide view: every object from its table, one group each, ordered by how
     * low on the screen it stands (lower in front), under the leftover OAM
     * sprites (the clock). */
    static ObPiece pcs[OB_N][64];
    static int npcs[OB_N];
    memset(npcs, 0, sizeof(npcs));
    memset(s_fk_now, 0, sizeof(s_fk_now));
    s_fk_now[OB_N].wide = wobj;
    if (wobj) {
        bool tall = s_snap_tall[120];
        for (int ob = 0; ob < OB_N; ++ob) {
            uint8_t id, fl;
            int sx, sy;
            npcs[ob] = 0;
            if (!ob_place(ob, &id, &fl, &sx, &sy)) continue;
            int k = ob_pieces(id, fl, sy, sx, false, pcs[ob], 64);
            if (!k) continue;
            {
                const BosObj *b = &s_ob_draw[ob];
                float bx = b->pos ? (float)b->X : (float)(sx + s_cam_draw), by = b->pos ? (float)b->Y : (float)(sy + s_camy_draw);
                s_fk_now[ob] = (FlRec){ b->pos, true, false,
                                        bx + s_ob_gs[ob][0], bx + s_ob_ge[ob][0], by + s_ob_gs[ob][1], by + s_ob_ge[ob][1],
                                        id, b->id ? 1 : (ob >= 1 && ob <= 10) ? 2 : 3 };
            }
            int x0 = 1 << 30, y0 = 1 << 30, x1 = -(1 << 30), y1 = -(1 << 30);
            for (int i = 0; i < k; ++i) {
                int py = pcs[ob][i].y + 1;
                if (pcs[ob][i].x < x0) x0 = pcs[ob][i].x;
                if (pcs[ob][i].x + 8 > x1) x1 = pcs[ob][i].x + 8;
                if (py < y0) y0 = py;
                if (py + (tall ? 16 : 8) > y1) y1 = py + (tall ? 16 : 8);
            }
            if (x1 - x0 > LY_SPR_W || y1 - y0 > LY_SPR_H) continue;
            if (s_ly_ng == LY_MAXG) return false;
            bool mv = glide;
            int g = s_ly_ng++;
            s_ly_g[g] = (LyGroup){ (fl & 0x20) != 0, mv,
                                   mv ? s_ob_gs[ob][0] : 0, mv ? s_ob_ge[ob][0] : 0,
                                   mv ? s_ob_gs[ob][1] : 0, mv ? s_ob_ge[ob][1] : 0,
                                   100 + (400 - y1), x0, y0, x1, y1, 0, ob, false };
            s_ly_nbehind += (fl & 0x20) != 0;
            npcs[ob] = k;
        }
    }
    /* Draw order: behind groups first, then front; within each, the group
     * whose first sprite comes later in s_slots lower down. */
    int n = 0;
    for (int pass = 0; pass < 2; ++pass) {
        int start = n;
        for (int g = 0; g < s_ly_ng; ++g) if (s_ly_g[g].behind == (pass == 0)) s_ly_draw[n++] = g;
        for (int a = start + 1; a < n; ++a) {           /* first descending */
            int v = s_ly_draw[a], b = a;
            while (b > start && s_ly_g[s_ly_draw[b - 1]].first < s_ly_g[v].first) { s_ly_draw[b] = s_ly_draw[b - 1]; --b; }
            s_ly_draw[b] = v;
        }
    }
    for (int i = 0; i < n; ++i) s_ly_g[s_ly_draw[i]].order = i;
    for (int g = 0; g < s_ly_ng; ++g) {
        const LyGroup *G = &s_ly_g[g];
        for (int y = 0; y < G->y1 - G->y0; ++y) memset(&s_ly_spr[g][y * LY_SPR_W], 0, (size_t)(G->x1 - G->x0) * 4);
    }
    /* Pixels in s_slots order; the mask holds positions as at the frame's own
     * picture (glide offset at phase 0: -1 x the glide when Smooth). */
    memset(s_ly_own, -1, sizeof(s_ly_own));
    for (int i = 0; i < s_nslots; ++i) {
        if (gof[i] < 0) continue;
        const LyGroup *G = &s_ly_g[gof[i]];
        LyDraw d = { gof[i], (int)lround(G->gsx), (int)lround(G->gsy) };
        ly_sprite_pixels(s_slots[i], ly_put, &d);
    }
    /* the objects' pieces, first piece on top (as OAM order) */
    for (int g = 0; g < s_ly_ng; ++g) {
        const LyGroup *G = &s_ly_g[g];
        if (G->obj < 0) continue;
        int ob = G->obj, ln = 120;
        bool tall = s_snap_tall[ln];
        uint16_t table = s_snap_table[ln];
        int rows = tall ? 16 : 8;
        for (int i = 0; i < npcs[ob]; ++i) {
            const ObPiece *q = &pcs[ob][i];
            uint8_t o[4] = { (uint8_t)q->y, q->tile, q->attr, 0 };
            for (int r = 0; r < rows; ++r) {
                int row = (q->attr & 0x80) ? rows - 1 - r : r;
                uint16_t pattern = sprite_pattern(o, tall, table, row);
                uint8_t lo = s_snap_chr[(pattern + (row & 7)) & 0x1FFF];
                uint8_t hi = s_snap_chr[(pattern + (row & 7) + 8) & 0x1FFF];
                if (!(lo | hi)) continue;
                for (int cc = 0; cc < 8; ++cc) {
                    int bit = (q->attr & 0x40) ? cc : 7 - cc;
                    int v = ((lo >> bit) & 1) | (((hi >> bit) & 1) << 1);
                    if (!v) continue;
                    int X = q->x + cc - G->x0, Y = q->y + 1 + r - G->y0;
                    if (X < 0 || Y < 0 || X >= LY_SPR_W || Y >= LY_SPR_H) continue;
                    uint32_t *dst = &s_ly_spr[g][Y * LY_SPR_W + X];
                    if (!*dst) *dst = ob_colour(ob, q->attr & 3, q->team, v) | 0xFF000000u;
                }
            }
        }
    }
    s_ly_ok = true;
    return true;
}

static int ly_add(CycLayer *L, int n, int max, const uint32_t *px, int w, int h, int stride, unsigned slot,
                  double x, double y, int k, int cx, int cy, int cw, int ch, int ow, int oh)
{
    if (n >= max || w <= 0 || h <= 0) return n;
    if (cw > 0) {                                     /* clip to the picture */
        int x1 = cx + cw, y1 = cy + ch;
        if (cx < 0) cx = 0;
        if (cy < 0) cy = 0;
        if (x1 > ow) x1 = ow;
        if (y1 > oh) y1 = oh;
        cw = x1 - cx; ch = y1 - cy;
        if (cw <= 0 || ch <= 0) return n;
    }
    L[n] = (CycLayer){ .pixels = px, .width = w, .height = h, .stride = stride, .slot = slot,
                       .version = s_ly_ver, .x = (float)x, .y = (float)y, .scale = (float)k,
                       .clip_x = cx, .clip_y = cy, .clip_w = cw, .clip_h = ch };
    return n + 1;
}

/* The layers for the picture at s_phase, at scale k (picture = ow x oh). */
static int ly_layers(CycLayer *L, int max, int k, int *pw, int *ph)
{
    Crop c = s_crop;
    if (s_smooth) { c.top += s_margin; c.bottom += s_margin; }
    int E = s_wide;                                     /* wide view: extra native px each side */
    int ow = (NES_W + 2 * E - c.left - c.right) * k, oh = (NES_H - c.top - c.bottom) * k;
    if (ow <= 0 || oh <= 0 || 6 + s_ly_ng > max) return 0;   /* HUD x2, PF, again opaque, + groups */
    bool pf = s_smooth && s_top >= 0 && s_ly_pf_h > 0;
    double fx = 0, fy = 0, fx0 = 0;
    if (pf) {
        fx = cam_shift(s_phase);
        fx0 = cam_shift(0);
        fy = s_smy.off - s_smy.vel * s_phase;
        fy = fy < -s_margin ? -s_margin : fy > s_margin ? s_margin : fy;
    }
    if (pf && E && s_ly_wide_on) {
        /* wide view: never past the rink's ends (rink columns 0 .. RINK_MIRROR) */
        double room = RINK_END - (NES_W + 2 * E);
        double L = s_cam_draw - E - fx, L0 = s_cam_draw - E - fx0;
        fx += L - (L < 0 ? 0 : L > room ? room : L);
        fx0 += L0 - (L0 < 0 ? 0 : L0 > room ? room : L0);
    }
    bool glide = ly_glide();
    double sx = pf ? (glide ? fx : fx0) : 0, sy = pf ? fy : 0;
    double p = s_phase;
    int n = 0;
    int pf_y0 = (s_top - c.top) * k, pf_y1 = (s_bot - c.top) * k;
    for (int opaque = 0; opaque < 2; ++opaque) {
        if (opaque) {
            if (!s_ly_nbehind) break;
            /* the behind sprites, then the background's opaque pixels over them */
            for (int i = 0; i < s_ly_ng; ++i) {
                const LyGroup *G = &s_ly_g[s_ly_draw[i]];
                if (!G->behind) continue;
                n = ly_add(L, n, max, s_ly_spr[s_ly_draw[i]], G->x1 - G->x0, G->y1 - G->y0, LY_SPR_W,
                           LY_SLOT_SPR + s_ly_draw[i],
                           (G->x0 + E + (G->fixed ? 0 : sx) + G->gsx + (G->gex - G->gsx) * p - c.left) * k, (G->y0 + (G->fixed ? 0 : sy) + G->gsy + (G->gey - G->gsy) * p - c.top) * k,
                           k, 0, 0, ow, oh, ow, oh);
            }
        }
        const uint32_t *hud = opaque ? s_ly_hud_op : s_ly_hud;
        unsigned hs = opaque ? LY_SLOT_HUD_OP : LY_SLOT_HUD;
        if (pf) {
            n = ly_add(L, n, max, hud, NES_W, NES_H, NES_W, hs, (E - c.left) * k, -c.top * k, k, 0, 0, ow, pf_y0, ow, oh);
            n = ly_add(L, n, max, hud, NES_W, NES_H, NES_W, hs, (E - c.left) * k, -c.top * k, k, 0, pf_y1, ow, oh - pf_y1, ow, oh);
            n = ly_add(L, n, max, opaque ? s_ly_pf_op : s_ly_pf, s_ly_pf_w, s_ly_pf_h, s_ly_pf_w,
                       opaque ? LY_SLOT_PF_OP : LY_SLOT_PF,
                       (fx - s_ly_mx + E - c.left) * k, (s_top - s_ly_pf_m + fy - c.top) * k,
                       k, 0, pf_y0, ow, pf_y1 - pf_y0, ow, oh);
        } else {
            n = ly_add(L, n, max, hud, NES_W, NES_H, NES_W, hs, (E - c.left) * k, -c.top * k, k, 0, 0, ow, oh, ow, oh);
        }
    }
    for (int i = 0; i < s_ly_ng; ++i) {
        const LyGroup *G = &s_ly_g[s_ly_draw[i]];
        if (G->behind) continue;
        n = ly_add(L, n, max, s_ly_spr[s_ly_draw[i]], G->x1 - G->x0, G->y1 - G->y0, LY_SPR_W,
                   LY_SLOT_SPR + s_ly_draw[i],
                   (G->x0 + E + (G->fixed ? 0 : sx) + G->gsx + (G->gex - G->gsx) * p - c.left) * k, (G->y0 + (G->fixed ? 0 : sy) + G->gsy + (G->gey - G->gsy) * p - c.top) * k,
                   k, 0, 0, ow, oh, ow, oh);
    }
    *pw = ow;
    *ph = oh;
    return n;
}

/* ---- the self-check (BOS_LAYER_CHECK=1) ---- */
static uint32_t s_ck_ours[NES_W * NES_H], s_ck_diff[NES_W * NES_H];
static int s_ck_on = -1, s_ck_dumps;
static long s_ck_checks, s_ck_bad;

static void ly_check(void)
{
    CycLayer L[CYC_MAX_LAYERS];
    int w = 0, h = 0, k_saved = s_scale;
    s_scale = 1;
    int n = ly_layers(L, CYC_MAX_LAYERS, 1, &w, &h);
    int rw = 0, rh = 0;
    const uint32_t *real = n > 0 ? present(NULL, &rw, &rh) : NULL;
    s_scale = k_saved;
    if (!real || rw != w || rh != h) {
        fprintf(stderr, "[bos layers] check frame %ld: no comparison (layers %d, %dx%d vs %dx%d)\n", s_frame, n, w, h, rw, rh);
        return;
    }
    for (int i = 0; i < w * h; ++i) s_ck_ours[i] = 0xFF000000u;
    for (int i = 0; i < n; ++i) {
        int xi = (int)lround(L[i].x), yi = (int)lround(L[i].y);
        int cx = 0, cy = 0, cx1 = w, cy1 = h;
        if (L[i].clip_w > 0) { cx = L[i].clip_x; cy = L[i].clip_y; cx1 = cx + L[i].clip_w; cy1 = cy + L[i].clip_h; }
        for (int ty = 0; ty < L[i].height; ++ty) {
            int Y = yi + ty;
            if (Y < cy || Y >= cy1) continue;
            for (int tx = 0; tx < L[i].width; ++tx) {
                int X = xi + tx;
                if (X < cx || X >= cx1) continue;
                uint32_t p = L[i].pixels[ty * L[i].stride + tx];
                if (p >> 24) s_ck_ours[Y * w + X] = p;
            }
        }
    }
    int bad = 0;
    for (int i = 0; i < w * h; ++i) {
        bool d = ((s_ck_ours[i] ^ real[i]) & 0xFFFFFFu) != 0;
        bad += d;
        s_ck_diff[i] = d ? 0xFFFF00FFu : (real[i] & 0xFF3F3F3Fu);
    }
    s_ck_checks++;
    if (!bad) {
        if (s_ck_checks % 10 == 0) fprintf(stderr, "[bos layers] %ld checks, %ld with differences\n", s_ck_checks, s_ck_bad);
        return;
    }
    s_ck_bad++;
    fprintf(stderr, "[bos layers] check frame %ld: %d px differ (%d layers, %d groups, camera %.2f, phase %.2f)\n",
            s_frame, bad, n, s_ly_ng, cam_shift(0), s_phase);
    if (s_ck_dumps < 5) {
        char p[64];
        snprintf(p, sizeof p, "layer_check_%ld_real.png", s_frame); cyc_write_png(p, real, w, h);
        snprintf(p, sizeof p, "layer_check_%ld_ours.png", s_frame); cyc_write_png(p, s_ck_ours, w, h);
        snprintf(p, sizeof p, "layer_check_%ld_diff.png", s_frame); cyc_write_png(p, s_ck_diff, w, h);
        s_ck_dumps++;
    }
}

/* BOS_WIDE_SHOT=1 (testing, also headless): every 300 frames the frame's own
 * picture composed from the layers on the CPU at scale 1 -> wide_<frame>.png
 * (BOS_WIDE_SHOT=N, N > 1: every N frames). */
static int present_layers(void *ctx, CycLayer *layers, int max, int *width, int *height);
static void ly_shot(void)
{
    static int every = -1;                  /* BOS_WIDE_SHOT=1: every 300 frames; =N (N > 1): every N */
    if (every < 0) { const char *e = getenv("BOS_WIDE_SHOT"); int v = e ? atoi(e) : 0; every = v == 1 ? 300 : v > 1 ? v : 0; }
    if (!every || s_frame % every) return;
    CycLayer L[CYC_MAX_LAYERS];
    int w = 0, h = 0, k_saved = s_scale;
    s_scale = 1;
    int n = present_layers(NULL, L, CYC_MAX_LAYERS, &w, &h);
    s_scale = k_saved;
    if (n <= 0 || w <= 0 || h <= 0 || w * h > (NES_W + 2 * WIDE_MAX) * NES_H) return;
    static uint32_t img[(NES_W + 2 * WIDE_MAX) * NES_H];
    for (int i = 0; i < w * h; ++i) img[i] = 0xFF000000u;
    for (int i = 0; i < n; ++i) {
        int yi = (int)lround(L[i].y);
        double kx = L[i].scale_x > 0 ? L[i].scale_x / (L[i].scale > 0 ? L[i].scale : 1) : 1;   /* stretched screens */
        int cx = 0, cy = 0, cx1 = w, cy1 = h;
        if (L[i].clip_w > 0) { cx = L[i].clip_x; cy = L[i].clip_y; cx1 = cx + L[i].clip_w; cy1 = cy + L[i].clip_h; }
        int X0 = (int)floor(L[i].x), X1 = (int)ceil(L[i].x + L[i].width * kx);
        for (int ty = 0; ty < L[i].height; ++ty)
            for (int X = X0; X < X1; ++X) {
                int tx = (int)floor((X + 0.5 - L[i].x) / kx), Y = yi + ty;
                if (tx < 0 || tx >= L[i].width) continue;
                if (X < cx || X >= cx1 || Y < cy || Y >= cy1 || X < 0 || X >= w || Y < 0 || Y >= h) continue;
                uint32_t p = L[i].pixels[ty * L[i].stride + tx];
                if (p >> 24) img[Y * w + X] = p;
            }
    }
    char path[64];
    snprintf(path, sizeof path, "wide_%05ld.png", s_frame);
    fprintf(stderr, "[bos wide] shot %ld mode %d: %d OAM sprites not claimed by an object (stretch %d wait %d wide %d ok %d)\n", s_frame, s_mode_draw, s_ly_leftover, s_stretch_on, s_stretch_wait, s_ly_wide_on, s_ly_ok);
    cyc_write_png(path, img, w, h);
}

static void fl_frame(bool fallback)
{
    if (!s_fk_log) return;
    static bool have;
    static const char *const SRC[] = { "-", "game", "recomputed", "last seen" };
    FlRec *F = &s_fk_now[OB_N], *P = &s_fk_prev[OB_N];
    F->fallback = fallback;
    if (have) {
        if (F->wide != P->wide)
            fprintf(s_fk_log, "%ld wide rink %s (mode %d, playfield %d-%d, camera %d/%d)\n", s_frame,
                    F->wide ? "ON" : "OFF", s_mode_draw, s_top, s_bot, s_cam_draw, s_camy_draw);
        if (F->fallback)
            fprintf(s_fk_log, "%ld FELL BACK to the CPU picture (%d sprite groups, mode %d)\n", s_frame, s_ly_ng, s_mode_draw);
        /* NES sprites no object claimed (not the clock): drawn from OAM as well,
         * so if they belong to an object it shows twice (a double image). */
        static int left_prev;
        int left = F->wide ? s_ly_leftover : 0;
        if (left != left_prev) {
            fprintf(s_fk_log, "%ld %d OAM sprites not claimed (mode %d)", s_frame, left, s_mode_draw);
            for (int sl = 0, shown = 0; F->wide && sl < 64 && shown < 12; ++sl) {
                const uint8_t *o = s_snap_oam + sl * 4;
                if (o[0] >= 0xEF || s_ob_oam_used[sl] || ((o[2] & 3) == 3 && o[0] < 40)) continue;
                fprintf(s_fk_log, " [y%d t%02X a%02X x%d]", o[0], o[1], o[2], o[3]);
                shown++;
            }
            fputc('\n', s_fk_log);
            left_prev = left;
        }
        for (int n = 0; n < OB_N && F->wide && P->wide; ++n) {
            FlRec *a = &s_fk_prev[n], *b = &s_fk_now[n];
            const BosObj *o = &s_ob_draw[n];
            bool inview = o->pos && o->X - s_cam_draw > -s_wide - 16 && o->X - s_cam_draw < NES_W + s_wide + 16;
            if (a->drawn && !b->drawn && inview)
                fprintf(s_fk_log, "%ld object %d VANISHED in view (x %d, game id %d, action %d)\n", s_frame, n,
                        o->X - s_cam_draw, o->id, o->act);
            if (!b->drawn) { if (s_fk_gone[n] < 1000) s_fk_gone[n]++; continue; }
            if (!a->drawn && s_fk_gone[n] > 0 && s_fk_gone[n] <= 30)
                fprintf(s_fk_log, "%ld object %d back after %d frame(s)\n", s_frame, n, s_fk_gone[n]);
            s_fk_gone[n] = 0;
            if (!a->drawn) continue;
            float jx = b->x0 - a->x1, jy = b->y0 - a->y1;
            if (fabsf(jx) > 1.5f || fabsf(jy) > 1.5f)
                fprintf(s_fk_log, "%ld object %d JUMPED %+.1f,%+.1f px (pose %s %d -> %s %d)\n", s_frame, n, jx, jy,
                        SRC[a->src], a->id, SRC[b->src], b->id);
            else if (a->src != b->src && a->id != b->id)
                fprintf(s_fk_log, "%ld object %d pose %s %d -> %s %d\n", s_frame, n, SRC[a->src], a->id, SRC[b->src], b->id);
        }
        fflush(s_fk_log);
    }
    memcpy(s_fk_prev, s_fk_now, sizeof(s_fk_prev));
    have = true;
}

static const uint32_t *present(void *ctx, int *width, int *height);
/* ---- full widescreen: screens with no wide picture are stretched ----
 * With a wide View, the rink screens show the real wide picture. Every other
 * screen (title, menus, team select, fights) used to sit in the middle with
 * black sides; now the NES picture is stretched sideways to fill the same
 * frame (as in the Final Fantasy and Mystic Quest ports: one shape for
 * everything). The stretch starts on a black picture (or after STRETCH_WAIT
 * frames if the game shows none), so a screen never jumps while it is seen;
 * the real wide picture comes back at once with the rink. */
enum { STRETCH_WAIT = 20 };
static bool picture_black(void)
{
    for (int y = s_crop.top; y < NES_H - s_crop.bottom; ++y)
        for (int x = s_crop.left; x < NES_W - s_crop.right; ++x) {
            uint32_t c = s_bg[y * NES_W + x];
            if (((c >> 16) & 0xFF) > 0x20 || ((c >> 8) & 0xFF) > 0x20 || (c & 0xFF) > 0x20) return false;
        }
    return true;
}
static void stretch_frame(void)
{
    if (s_wide <= 0 || s_ly_wide_on) { s_stretch_on = false; s_stretch_wait = 0; return; }
    if (s_stretch_on) return;
    if (picture_black() || ++s_stretch_wait >= STRETCH_WAIT) s_stretch_on = true;
}
/* The game's 256 columns (at e_px .. ow - e_px) stretched over the whole picture. */
static void stretch_layers(CycLayer *L, int n, int ow, double e_px)
{
    if (ow <= 2 * e_px) return;
    double sx = ow / (ow - 2 * e_px);
    for (int i = 0; i < n; ++i) {
        float k = L[i].scale > 0 ? L[i].scale : 1.0f;
        L[i].x = (float)((L[i].x - e_px) * sx);
        L[i].scale_x = (float)(k * sx);
        if (L[i].clip_w > 0) {
            double x0 = (L[i].clip_x - e_px) * sx, x1 = (L[i].clip_x + L[i].clip_w - e_px) * sx;
            int cx0 = (int)floor(x0), cx1 = (int)ceil(x1);
            if (cx0 < 0) cx0 = 0;
            if (cx1 > ow) cx1 = ow;
            L[i].clip_x = cx0;
            L[i].clip_w = cx1 > cx0 ? cx1 - cx0 : 1;
        }
    }
}

static int present_layers(void *ctx, CycLayer *layers, int max, int *width, int *height)
{
    if (s_prepared != s_frame) {                     /* as present(): 60 pictures a second */
        int w, h;
        const uint32_t *live = cyc_render_present(&w, &h);
        if (!live || w != NES_W || h != NES_H) return 0;
        prepare(live);
    }
    bool fresh = s_ly_built != s_prepared || s_ly_built_margin != s_margin;
    if (fresh) {
        ly_build();
        s_ly_built = s_prepared;
        s_ly_built_margin = s_margin;
        if (s_ck_on < 0) { const char *e = getenv("BOS_LAYER_CHECK"); s_ck_on = e && e[0] == '1'; }
        if (s_ck_on && s_ly_ok && !s_wide && s_phase == 0 && s_frame % 60 == 0) ly_check();
        stretch_frame();
    }
    int n = 0;
    if (s_ly_ok) n = ly_layers(layers, max, s_scale, width, height);
    if (fresh) fl_frame(n <= 0);
    if (n > 0) {
        if (s_stretch_on) stretch_layers(layers, n, *width, (double)s_wide * s_scale);
        return n;
    }
    /* Not built (no sprite layers, sprite limit on, too many groups): the CPU picture as one layer. */
    int w = 0, h = 0;
    const uint32_t *pic = present(ctx, &w, &h);
    if (!pic || w <= 0 || h <= 0 || max < 1) return 0;
    int ex = s_wide * s_scale;                          /* wide view: the game's picture in the middle */
    layers[0] = (CycLayer){ .pixels = pic, .width = w, .height = h, .stride = w,
                            .slot = LY_SLOT_SPR + LY_MAXG, .version = 0, .x = (float)ex, .y = 0, .scale = 1 };
    *width = w + 2 * ex;
    *height = h;
    if (s_stretch_on) stretch_layers(layers, 1, *width, ex);
    return 1;
}

static void present_phase(void *ctx, double phase)
{
    (void)ctx;
    s_phase = phase;
}

/* ---- settings ---- */
static bool parse_crop(const char *s, Crop *out)
{
    int t, b, l, r;
    char tail;
    if (!s || sscanf(s, "%d,%d,%d,%d%c", &t, &b, &l, &r, &tail) != 4) return false;
    if (t < 0 || b < 0 || l < 0 || r < 0 || t > CROP_MAX || b > CROP_MAX || l > CROP_MAX || r > CROP_MAX)
        return false;
    out->top = t; out->bottom = b; out->left = l; out->right = r;
    return true;
}

static void load_setting(void *ctx, const char *key, const char *value)
{
    (void)ctx;
    int v = atoi(value);
    if      (!strcmp(key, "OverscanTop"))    s_crop_saved.top = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "OverscanBottom")) s_crop_saved.bottom = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "OverscanLeft"))   s_crop_saved.left = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "OverscanRight"))  s_crop_saved.right = clampi(v, 0, CROP_MAX);
    else if (!strcmp(key, "SmoothCamera"))   s_smooth = s_smooth_saved = clampi(v, 0, 3);
    else if (!strcmp(key, "SmoothMargin"))   s_margin = s_margin_saved = clampi(v, 1, BOS_SMOOTH_MARGIN_MAX);
    else if (!strcmp(key, "NoSpriteLimit"))  s_unlimit = s_unlimit_saved = v != 0;
    else if (!strcmp(key, "SpriteOrder"))    s_order = s_order_saved = clampi(v, 0, 1);
    else if (!strcmp(key, "PresentRate"))    s_present_rate = s_rate_saved = clampi(v, 0, 1000);
    else if (!strcmp(key, "FlashSoften"))    s_soft = s_soft_saved = clampi(v, 0, SOFT_MODES - 1);
    else if (!strcmp(key, "FlashColour"))    s_tint = s_tint_saved = clampi(v, 0, TINT_COUNT - 1);
    else if (!strcmp(key, "CharGlide"))      s_glide = s_glide_saved = clampi(v, 0, GLIDE_MODES - 1);
    else if (!strcmp(key, "PresentScale"))   s_scale = s_scale_saved = clampi(v, 1, SCALE_MAX);
    else if (!strcmp(key, "PeriodMinutes") && period_ok(v)) s_period = s_period_saved = v;
    else if (!strcmp(key, "WideView"))       s_wide = s_wide_saved = clampi(v, 0, WIDE_MAX);
    s_crop = s_crop_saved;
}

static void save_settings(void *ctx, FILE *f)
{
    (void)ctx;
    fprintf(f, "OverscanTop = %d\n", s_crop_saved.top);
    fprintf(f, "OverscanBottom = %d\n", s_crop_saved.bottom);
    fprintf(f, "OverscanLeft = %d\n", s_crop_saved.left);
    fprintf(f, "OverscanRight = %d\n", s_crop_saved.right);
    fprintf(f, "SmoothCamera = %d\n", s_smooth_saved);
    fprintf(f, "SmoothMargin = %d\n", s_margin_saved);
    fprintf(f, "NoSpriteLimit = %d\n", s_unlimit_saved);
    fprintf(f, "SpriteOrder = %d\n", s_order_saved);
    fprintf(f, "FlashSoften = %d\n", s_soft_saved);
    fprintf(f, "FlashColour = %d\n", s_tint_saved);
    fprintf(f, "CharGlide = %d\n", s_glide_saved);
    fprintf(f, "PresentRate = %d\n", s_rate_saved);
    fprintf(f, "PresentScale = %d\n", s_scale_saved);
    fprintf(f, "PeriodMinutes = %d\n", s_period_saved);
    fprintf(f, "WideView = %d\n", s_wide_saved);
}

/* ---- period length (see the top of the file) ---- */
static void frame_begin(void *ctx)
{
    (void)ctx;
    static uint8_t prev[4];
    static bool have;
    const uint8_t *ram = cyc_cpu_ram();
    if (!ram) return;
    uint8_t now[4] = { ram[0xC0], ram[0xC1], ram[0xC2], ram[0xC3] };
    bool fresh = now[0] == 2 && !now[1] && !now[2] && !now[3];
    if (fresh && have && memcmp(prev, now, sizeof(now)) && s_period != 20) {
        cyc_mod_poke(0x00C0, (uint8_t)(s_period / 10));
        cyc_mod_poke(0x00C1, (uint8_t)(s_period % 10));
        now[0] = (uint8_t)(s_period / 10);
        now[1] = (uint8_t)(s_period % 10);
    }
    memcpy(prev, now, sizeof(prev));
    have = true;
}

/* ---- per frame ---- */
static FILE *s_log, *s_oam_log, *s_ram_log;

static void restart(void)
{
    s_prev_x = s_prev_y = -1;
    bos_smooth_set_margin(&s_smy, s_margin, false);
    bos_smooth_reset(&s_smy);
    memset(&s_cam, 0, sizeof(s_cam));
    wide_reset();
}

static void power_on(void *ctx)
{
    (void)ctx;
    s_frame = 0;
    restart();
    if (s_log) { fprintf(s_log, "# power on\n"); fflush(s_log); }
}

static void state_loaded(void *ctx)
{
    (void)ctx;
    restart();
    if (s_log) { fprintf(s_log, "# state loaded at frame %ld\n", s_frame); fflush(s_log); }
}

static int wrap_step(int d, int span) { d %= span; if (d < 0) d += span; return d >= span / 2 ? d - span : d; }

/* The camera's step: across two nametables (512) or, for a game that keeps
 * to one, 256; whichever is the shorter move. */
static int step_x(int d)
{
    int a = wrap_step(d, SCROLL_W), b = wrap_step(d, 256);
    return abs(b) < abs(a) ? b : a;
}

static void frame_end(void *ctx)
{
    (void)ctx;
    long f = s_frame++;
    static bool capture_on;
    s_phase = 0;
    s_extras.present_rate = (unsigned)s_present_rate;
    if (!capture_on) {
        cyc_render_capture_background(true);   /* whole from the next frame */
        capture_on = true;
    }

    find_playfield();
    bool on = s_top >= 0;
    int x = cyc_render_line_scroll_x(s_line);
    int y = cyc_render_line_scroll_y(s_line) - (s_line - s_top);   /* the playfield's top row */
    if (on) y = ((y % SCROLL_H) + SCROLL_H) % SCROLL_H;
    int dx = on && s_prev_x >= 0 ? step_x(x - s_prev_x) : 0;
    int dy = on && s_prev_y >= 0 ? wrap_step(y - s_prev_y, SCROLL_H) : 0;
    s_prev_x = on ? x : -1;
    s_prev_y = on ? y : -1;
    cam_frame(on, dx);
    int ox = (int)lround(s_cam.cam - s_cam.x);   /* how far the picture's camera trails */
    int oy = bos_smooth_frame(&s_smy, on, dy);
    flash_frame(on, dx, dy);
    glide_frame(on, dx, dy);
    wide_frame();
    if (s_present_rate > 60) {
        /* In-between pictures may be drawn while the next frame runs on
         * another thread: take the snapshot now, while the machine is idle. */
        int w, h;
        const uint32_t *live = cyc_render_present(&w, &h);
        if (live && w == NES_W && h == NES_H) prepare(live);
    }

    if (s_ram_log) {
        const uint8_t *ram = cyc_cpu_ram();
        if (ram) fwrite(ram, 1, 2048, s_ram_log);
    }
    if (s_present_rate > 60) ly_shot();
    /* BOS_MOTION_TRACE=FILE (testing, headless too): for each of the frame's
     * pictures, the view's left rink column and every drawn object's rink x/y. */
    static FILE *mt;
    static int mt_on = -1;
    if (mt_on < 0) { const char *e = getenv("BOS_MOTION_TRACE"); mt_on = e && *e; if (mt_on) mt = fopen(e, "w"); }
    if (mt && s_present_rate > 60) {
        CycLayer L[CYC_MAX_LAYERS];
        int w, h;
        present_layers(NULL, L, CYC_MAX_LAYERS, &w, &h);       /* builds the frame */
        for (int q = 0; q < 4; ++q) {
            double ph = q / 4.0, fx = s_top >= 0 && s_smooth ? cam_shift(ph) : 0;
            if (s_wide && s_ly_wide_on) {
                double room = RINK_END - (NES_W + 2 * s_wide), Lv = s_cam_draw - s_wide - fx;
                fx += Lv - (Lv < 0 ? 0 : Lv > room ? room : Lv);
            }
            fprintf(mt, "%ld %.2f %d %.3f", s_frame, ph, s_mode_draw, s_cam_draw - s_wide - fx);
            for (int g = 0; g < s_ly_ng; ++g) {
                const LyGroup *G = &s_ly_g[g];
                if (G->obj < 0) continue;
                const BosObj *b = &s_ob_draw[G->obj];
                fprintf(mt, " %d:%.3f,%.3f", G->obj, b->X + G->gsx + (G->gex - G->gsx) * ph, b->Y + G->gsy + (G->gey - G->gsy) * ph);
            }
            fputc('\n', mt);
        }
        s_phase = 0;
    }
    if (s_fk_log && s_present_rate > 60) {         /* headless: build the layers every frame to check them */
        CycLayer L[CYC_MAX_LAYERS];
        int w, h;
        present_layers(NULL, L, CYC_MAX_LAYERS, &w, &h);
    }
    if (s_oam_log) {
        const uint8_t *oam = cyc_render_oam();
        fprintf(s_oam_log, "%ld", f);
        for (int i = 0; i < 64; ++i)
            fprintf(s_oam_log, " %02x%02x%02x%02x", oam[i * 4], oam[i * 4 + 1], oam[i * 4 + 2], oam[i * 4 + 3]);
        fputc('\n', s_oam_log);
    }
    if (!s_log) return;
    const uint8_t *oam = cyc_render_oam();
    int n = 0;
    for (int i = 0; i < 64; ++i) n += oam[i * 4] < 0xEF;
    if (!on) { fprintf(s_log, "%6ld  off  %3d  %3d\n", f, n, busiest_line()); fflush(s_log); return; }
    fprintf(s_log, "%6ld  %4d  %+3d  %4d  %+3d  %3d  %3d  %3d  %3d  %+2d  %+2d  %2d  %2d\n",
            f, x, dx, y, dy, s_top, s_bot, n, busiest_line(), ox, oy, s_flashing, s_gliding);
    fflush(s_log);
}

/* ---- options ---- */
static const CycHostOption s_options[] = {
    { "--scroll-log",      true, "FILE: log the playfield scroll and sprite counts every frame" },
    { "--oam-log",         true, "FILE: the frame's 64 sprite entries (Y tile attr X, hex) every frame" },
    { "--flicker-log",     true, "FILE: wide view check: objects vanishing/jumping, wide rink on/off, CPU fallbacks" },
    { "--ram-log",         true, "FILE: the 2 KB of CPU RAM at every frame's end (binary, 2048 bytes a frame)" },
    { "--scroll-line",     true, "N: playfield line the scroll is sampled on (default 120)" },
    { "--overscan",        true, "T,B,L,R: crop this many pixels for this run" },
    { "--smooth",          true, "0-3: eased camera off / calm / calmer / slowest for this run" },
    { "--smooth-margin",   true, "N: smoothing margin in px, 1-12 (default 3)" },
    { "--no-sprite-limit", true, "0|1: draw every sprite (no flicker) for this run" },
    { "--sprite-order",    true, "0|1: overlaps in the game's order / lower on screen in front" },
    { "--flash-soften",    true, "0-4: player flash as the game / soft / none / slow pulse / steady glow" },
    { "--flash-colour",    true, "0-5: highlight colour: game's white / gold / blue / green / pink / lavender" },
    { "--char-glide",      true, "0|1|2: players glide off / smooth (1/60 s behind) / low lag (predicts)" },
    { "--present-rate",    true, "N: pictures per second, e.g. 120 or 240 (0: one per frame)" },
    { "--present-scale",   true, "K: picture scale 1-6 (default 4)" },
    { "--wide",            true, "N: wide view, N more native px of rink each side (0 = the game's view, max 128)" },
    { "--period",          true, "5|10|15|20: period length in game minutes for this run (20: the game's)" },
};

static bool parse_int(const char *value, int lo, int hi, int *out)
{
    char *end;
    long v = strtol(value, &end, 10);
    if (!*value || *end || v < lo || v > hi) return false;
    *out = (int)v;
    return true;
}

static bool option(void *ctx, const char *name, const char *value)
{
    if (!strcmp(name, "--period")) {
        int v;
        if (!parse_int(value, 5, 20, &v) || !period_ok(v)) return false;
        s_period = v;
        return true;
    }
    (void)ctx;
    if (!strcmp(name, "--flicker-log")) {
        if (s_fk_log) fclose(s_fk_log);
        s_fk_log = fopen(value, "w");
        if (!s_fk_log) { perror(value); return false; }
        fprintf(s_fk_log, "# frame  event   (objects 1-10 skaters, 11-12 goalies, 13 puck, 0/14/15 others)\n");
        return true;
    }
    if (!strcmp(name, "--ram-log")) {
        if (s_ram_log) fclose(s_ram_log);
        s_ram_log = fopen(value, "wb");
        if (!s_ram_log) { perror(value); return false; }
        return true;
    }
    if (!strcmp(name, "--scroll-log") || !strcmp(name, "--oam-log")) {
        bool scroll = name[2] == 's';
        FILE **fp = scroll ? &s_log : &s_oam_log;
        if (*fp) fclose(*fp);
        *fp = fopen(value, "w");
        if (!*fp) { perror(value); return false; }
        if (scroll)
            fprintf(*fp, "# frame  scrollX  dx  scrollY  dy  top  bottom  sprites  busiestLine  shiftX  shiftY  flashing  gliding\n");
        return true;
    }
    if (!strcmp(name, "--scroll-line"))    return parse_int(value, 1, NES_H - 2, &s_line);
    if (!strcmp(name, "--overscan"))       return parse_crop(value, &s_crop);
    if (!strcmp(name, "--smooth"))         return parse_int(value, 0, 3, &s_smooth);
    if (!strcmp(name, "--smooth-margin"))  return parse_int(value, 1, BOS_SMOOTH_MARGIN_MAX, &s_margin);
    if (!strcmp(name, "--no-sprite-limit")) return parse_int(value, 0, 1, &s_unlimit);
    if (!strcmp(name, "--sprite-order"))   return parse_int(value, 0, 1, &s_order);
    if (!strcmp(name, "--char-glide"))     return parse_int(value, 0, GLIDE_MODES - 1, &s_glide);
    if (!strcmp(name, "--flash-colour"))   return parse_int(value, 0, TINT_COUNT - 1, &s_tint);
    if (!strcmp(name, "--flash-soften"))   return parse_int(value, 0, SOFT_MODES - 1, &s_soft);
    if (!strcmp(name, "--present-scale"))  return parse_int(value, 1, SCALE_MAX, &s_scale);
    if (!strcmp(name, "--wide"))           return parse_int(value, 0, WIDE_MAX, &s_wide);
    if (!strcmp(name, "--present-rate")) {
        if (!parse_int(value, 0, 1000, &s_present_rate)) return false;
        s_extras.present_rate = (unsigned)s_present_rate;
        return true;
    }
    return false;
}

/* ---- the in-game menu (recomp-ui runtime menu) ----
 * A change applies at once and is saved to config.ini [Game]. */
#ifdef CYC_WITH_RECOMP_UI
#include "recomp_runtime_ui.h"

static const char *const RATE_CHOICES[] = { "60 (off)", "120", "180", "240" };
static const int RATE_VALUES[] = { 0, 120, 180, 240 };
static const char *const CAM_CHOICES[] = { "Off", "Calm", "Calmer", "Slowest" };
static const char *const GLIDE_CHOICES[] = { "Off", "Smooth", "Low lag" };
static const char *const ORDER_CHOICES[] = { "Game's order", "Lower on screen in front" };
static const char *const SOFT_CHOICES[] = { "Off (as the game)", "Soft", "Slow pulse", "Steady glow", "None" };
static const int SOFT_VALUES[] = { SOFT_OFF, SOFT_SOFT, SOFT_PULSE, SOFT_STEADY, SOFT_NONE };
static const char *const TINT_CHOICES[] = { "Game's white", "Gold", "Sky blue", "Green", "Pink", "Lavender" };
static const char *const CROP_CHOICES[] = { "Off", "Standard", "More", "Custom (config.ini)" };
static const Crop CROP_PRESETS[] = { { 0, 0, 0, 0 }, { 8, 8, 8, 8 }, { 12, 12, 12, 12 } };
static const char *const PERIOD_CHOICES[] = { "5:00 (40 s)", "10:00 (1:20)", "15:00 (2:00)", "20:00 (2:40, the game's)" };
static const int PERIOD_VALUES[] = { 5, 10, 15, 20 };
static const char *const VIEW_CHOICES[] = { "Normal (the game's)", "Wide", "Wider" };
static const int VIEW_VALUES[] = { 0, 64, 96 };

static const RecompRuntimeUiItem s_menu[] = {
    { "bos.smooth", "Smooth motion", "Smooth camera",
      "Smooths out the game's jumpy camera (its 2-7 pixel steps and sudden turns on long shots): the view "
      "glides and turns gently instead. Calm: closest to the game. Calmer: softer. Slowest: the gentlest, "
      "trails the game's camera furthest on long shots (the puck always stays on screen).",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, CAM_CHOICES, 4, NULL },
    { "bos.rate", "Smooth motion", "Pictures per second",
      "Extra pictures between the NES's 60 frames: the camera moves a fraction of a pixel in each. "
      "Pick your monitor's refresh rate or lower (180 suits a 240 Hz FreeSync monitor).",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, RATE_CHOICES, 4, RATE_VALUES },
    { "bos.glide", "Smooth motion", "Player glide",
      "With 120/180/240 pictures per second, players glide between the game's positions instead of hopping. "
      "Smooth: steadiest, drawn up to 1/60 s behind. Low lag: no delay, can wobble a hair when a player turns.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 2, 1, GLIDE_CHOICES, 3, NULL },
    { "bos.unlimit", "Picture", "No sprite flicker",
      "Draws every sprite every frame instead of the NES's 8 per line, so players stop flashing.",
      RECOMP_RUNTIME_UI_BOOL, 0, 1, 1, NULL, 0, NULL },
    { "bos.soften", "Picture", "Player flashing",
      "The game flashes the player with the puck bright white 10 times a second. Slow pulse: he fades "
      "gently in and out instead. Steady glow: a calm constant colour, no flashing. Soft: a faint fast flash. "
      "None: no highlight at all.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 4, 1, SOFT_CHOICES, 5, SOFT_VALUES },
    { "bos.tint", "Picture", "Highlight colour",
      "The colour of the puck carrier's highlight (Soft, Slow pulse, Steady glow).",
      RECOMP_RUNTIME_UI_CHOICE, 0, 5, 1, TINT_CHOICES, 6, NULL },
    { "bos.order", "Picture", "Overlapping sprites",
      "Which sprite is in front where two overlap (with No sprite flicker on).",
      RECOMP_RUNTIME_UI_CHOICE, 0, 1, 1, ORDER_CHOICES, 2, NULL },
    { "bos.period", "Game", "Period length",
      "How long each period lasts on the game's clock (real time in brackets: the clock runs fast). "
      "Starts with the next period. This one changes the game itself, not just the picture.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, PERIOD_CHOICES, 4, PERIOD_VALUES },
    { "bos.view", "Picture", "View",
      "Shows more of the rink to the left and right, with every player and the puck drawn, "
      "including the ones the NES leaves off its screen. Wide: 64 more pixels each side (half as wide again). "
      "Wider: 96 each side. The rink fills in as you play and is remembered.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 2, 1, VIEW_CHOICES, 3, VIEW_VALUES },
    { "bos.crop", "Picture", "Edge crop",
      "Hides the screen edges where the NES draws scrolling garbage. Standard: 8 pixels.",
      RECOMP_RUNTIME_UI_CHOICE, 0, 3, 1, CROP_CHOICES, 4, NULL },
};

static bool key_is(const RecompRuntimeUiItem *it, const char *k) { return it->key && !strcmp(it->key, k); }

static int crop_preset(void)
{
    for (int i = 0; i < 3; ++i) {
        const Crop *c = &CROP_PRESETS[i];
        if (s_crop.top == c->top && s_crop.bottom == c->bottom && s_crop.left == c->left && s_crop.right == c->right)
            return i;
    }
    return 3;
}

static int menu_get(void *ctx, const RecompRuntimeUiItem *it, int *out)
{
    (void)ctx;
    if (key_is(it, "bos.smooth")) *out = s_smooth;
    else if (key_is(it, "bos.rate")) {
        *out = 0;
        for (int i = 0; i < 4; ++i) if (RATE_VALUES[i] == s_present_rate) *out = RATE_VALUES[i];
    }
    else if (key_is(it, "bos.unlimit")) *out = s_unlimit;
    else if (key_is(it, "bos.order")) *out = s_order;
    else if (key_is(it, "bos.soften")) *out = s_soft;
    else if (key_is(it, "bos.glide")) *out = s_glide;
    else if (key_is(it, "bos.tint")) *out = s_tint;
    else if (key_is(it, "bos.crop")) *out = crop_preset();
    else if (key_is(it, "bos.period")) *out = s_period;
    else if (key_is(it, "bos.view")) {
        *out = 0;
        for (int i = 0; i < 3; ++i) if (VIEW_VALUES[i] == s_wide) *out = VIEW_VALUES[i];
    }
    else return 0;
    return 1;
}

static int menu_set(void *ctx, const RecompRuntimeUiItem *it, int v)
{
    (void)ctx;
    if (key_is(it, "bos.smooth")) { s_smooth = s_smooth_saved = clampi(v, 0, 3); restart(); s_prepared = -1; }
    else if (key_is(it, "bos.rate")) {
        s_present_rate = s_rate_saved = clampi(v, 0, 1000);
        s_extras.present_rate = (unsigned)s_present_rate;
    }
    else if (key_is(it, "bos.unlimit")) { s_unlimit = s_unlimit_saved = v != 0; s_prepared = -1; }
    else if (key_is(it, "bos.order")) { s_order = s_order_saved = clampi(v, 0, 1); s_prepared = -1; }
    else if (key_is(it, "bos.glide")) s_glide = s_glide_saved = clampi(v, 0, GLIDE_MODES - 1);
    else if (key_is(it, "bos.tint")) { s_tint = s_tint_saved = clampi(v, 0, TINT_COUNT - 1); s_prepared = -1; }
    else if (key_is(it, "bos.soften")) { s_soft = s_soft_saved = clampi(v, 0, SOFT_MODES - 1); s_prepared = -1; }
    else if (key_is(it, "bos.period")) {
        if (!period_ok(v)) return 0;
        s_period = s_period_saved = v;
    }
    else if (key_is(it, "bos.view")) {
        if (v != 0 && v != 64 && v != 96) return 0;
        s_wide = s_wide_saved = v;
        s_prepared = -1;
    }
    else if (key_is(it, "bos.crop")) {
        if (v < 0 || v > 2) return 0;              /* Custom: edit config.ini */
        s_crop = s_crop_saved = CROP_PRESETS[v];
    }
    else return 0;
    return 1;
}

static int menu_enabled(void *ctx, const RecompRuntimeUiItem *it)
{
    (void)ctx;
    if (key_is(it, "bos.order")) return s_unlimit;
    if (key_is(it, "bos.view")) return 1;
    if (key_is(it, "bos.glide")) return s_present_rate > 60;
    if (key_is(it, "bos.tint")) return s_soft != SOFT_OFF && s_soft != SOFT_NONE;
    return 1;
}

static const RecompRuntimeUiCallbacks s_menu_callbacks = {
    .get_value = menu_get, .set_value = menu_set, .is_enabled = menu_enabled,
};
#define BOS_MENU_ITEMS     s_menu
#define BOS_MENU_COUNT     (sizeof(s_menu) / sizeof(s_menu[0]))
#define BOS_MENU_CALLBACKS (&s_menu_callbacks)
#else
#define BOS_MENU_ITEMS     NULL
#define BOS_MENU_COUNT     0
#define BOS_MENU_CALLBACKS NULL
#endif

static CycHostExtras s_extras = {
    .present         = present,
    .load_setting    = load_setting,
    .save_settings   = save_settings,
    .power_on        = power_on,
    .frame_begin     = frame_begin,
    .frame_end       = frame_end,
    .options         = s_options,
    .option_count    = sizeof(s_options) / sizeof(s_options[0]),
    .option          = option,
    .state_loaded    = state_loaded,
    .present_phase   = present_phase,
    .present_from_snapshot = true,
    .present_layers  = present_layers,
    .menu_items      = BOS_MENU_ITEMS,
    .menu_item_count = BOS_MENU_COUNT,
    .menu_callbacks  = BOS_MENU_CALLBACKS,
};

const CycHostExtras *cyc_host_extras(void) { return &s_extras; }
