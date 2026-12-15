/*
 * LOCK - a color lock screen for the TI-84 Plus CE
 *
 * Run the program to lock the calculator; [2nd][ON] turns the calculator off
 * and it wakes back into the lock screen. The passcode (4-16 keys) is set
 * on first launch and stored salted + hashed in the archived appvar LockScr.
 * After unlocking, a settings menu lets you change the passcode, theme and
 * clock format.
 */

#include <graphx.h>
#include <intce.h>
#include <fileioc.h>
#include <keypadc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <sys/basicusb.h>
#include <sys/lcd.h>
#include <sys/power.h>
#include <sys/rtc.h>
#include <sys/timers.h>
#include <ti/getcsc.h>
#include <ti/screen.h>
#include <usbdrvce.h>

/* ---- assembly routines (lowlevel.asm) ------------------------------------- */
unsigned int lock_hash(const void *data, uint8_t len, unsigned int seed);
void lock_wipe(void *data, uint8_t len);
void lock_power_off(void);
void lock_pack_1bpp(uint8_t *buf);
void lock_wait_irq(void);

/* ---- configuration ----------------------------------------------------- */

/*
 * LOCK_LITE=1 builds the "Lock-Lite" program (make lite): only the blocky
 * font, no Font row in settings, no capture of the calculator's own font.
 */
#ifndef LOCK_LITE
#define LOCK_LITE 0
#endif
#define APPVAR_NAME     "LockScr"
#define SETTINGS_MAGIC  0x4C434B31 /* "LCK1" */
#define PIN_MIN         4
#define PIN_MAX         16
#define HASH_ROUNDS     200
#define FAILS_PER_LOCK  5
#define NAME_MAX        20      /* characters in the lock screen name */
#define DIM_SECONDS     60      /* idle time before the screen dims */
#define OFF_SECONDS     180     /* idle time before it turns off */

/* ---- palette layout ---------------------------------------------------- */
#define GRAD_COLORS 64          /* 0..63 background gradient */
#define C_WHITE     64
#define C_SOFT      65          /* muted text */
#define C_ACCENT    66
#define C_ERROR     67
#define C_OK        68
#define C_PANEL     69
#define C_DARK      70
#define C_SELECT    71
#define C_TAG_2ND   72          /* "2nd" tag: light blue, whatever the theme */
#define C_TAG_ALPHA 73          /* "ALPHA" tag: yellow-green */
#define NUM_COLORS  74
#define C_TRANSP    255

typedef struct {
    const char *name;
    uint8_t top[3];
    uint8_t bottom[3];
    uint8_t accent[3];
} theme_t;

static const theme_t themes[] = {
    { "Ocean",    { 10,  40, 110}, {  0, 170, 200}, { 90, 220, 255} },
    { "Sunset",   { 60,  20,  90}, {250, 120,  60}, {255, 200,  90} },
    { "Forest",   {  5,  40,  25}, { 60, 160,  80}, {160, 240, 140} },
    { "Grape",    { 30,   0,  60}, {170,  60, 200}, {230, 160, 255} },
    { "Midnight", {  0,   0,   0}, { 40,  40,  70}, {150, 150, 255} },
    { "Crimson",  { 40,   0,  10}, {200,  20,  50}, {255, 140, 150} },
    { "Mint",     { 20,  80,  80}, {150, 240, 200}, {255, 255, 255} },
};
#define NUM_THEMES (sizeof(themes) / sizeof(themes[0]))

typedef struct {
    uint32_t magic;
    uint8_t pin_len;
    uint8_t theme;
    uint8_t clock24;
    unsigned int salt;
    unsigned int hash;
    /* fields below were added later; older saves are read without them */
    uint8_t always_on;      /* 1 = only dim when idle, never turn off */
    /* always-on display look */
    uint8_t aod_show;       /* AOD_SHOW_* bits */
    uint8_t aod_size;       /* index into aod_sizes */
    uint8_t aod_unused;     /* was the text colour; text is now always white */
    uint8_t aod_pos;        /* 0 top, 1 middle, 2 bottom */
    uint8_t aod_bright;     /* index into aod_bright_names */
    uint8_t aod_bg;         /* index into aod_bgs (0 = black) */
    char name[NAME_MAX + 1];    /* shown under the clock; "" = none */
    uint8_t font;           /* FONT_*: clock, name and date */
} settings_t;

enum { FONT_BLOCKY, FONT_STANDARD, NUM_FONTS };
#if !LOCK_LITE
static const char *const font_names[NUM_FONTS] = { "Blocky", "Standard" };
#endif

#define AOD_SHOW_DATE     (1 << 0)
#define AOD_SHOW_BATTERY  (1 << 1)
#define AOD_SHOW_LOCKED   (1 << 2)
#define AOD_HIDE_NAME     (1 << 3)  /* inverted so earlier saves show the name */

/*
 * Clock text scale in halves: 4.5x, 5.5x, 6x, 6.5x. The same in 12- and
 * 24-hour mode; 6.5x is the largest where "12:00 PM" still fits the width.
 */
static const uint8_t aod_sizes[] = { 9, 11, 12, 13 };
static const char *const aod_size_names[] = { "Small", "Medium", "Large", "Huge" };
#define NUM_AOD_SIZES 4

/*
 * Always-on backgrounds; the text is always white, so there's no white
 * background. "Theme" (index 1) uses the theme's darkest colour.
 */
typedef struct { const char *name; uint8_t bg[3]; } aod_style_t;
static const aod_style_t aod_bgs[] = {
    { "Black",    {  0,   0,   0} },
    { "Theme",    {  0,   0,   0} },
    { "Navy",     {  0,  20,  60} },
    { "Charcoal", { 40,  40,  40} },
    { "Maroon",   { 70,   0,  10} },
    { "Forest",   {  0,  50,  20} },
    { "Purple",   { 40,   0,  60} },
};
#define NUM_AOD_BGS (sizeof(aod_bgs) / sizeof(aod_bgs[0]))

static const char *const aod_pos_names[] = { "Top", "Middle", "Bottom" };
static const char *const aod_bright_names[] = { "Dim", "Dimmer", "Dimmest" };

static settings_t cfg;

static void aod_defaults(void)
{
    cfg.aod_show = AOD_SHOW_DATE | AOD_SHOW_BATTERY | AOD_SHOW_LOCKED;
    cfg.aod_size = 2;               /* Large */
    cfg.aod_pos = 1;                /* Middle */
    cfg.aod_bright = 1;             /* Dimmer: the same level as normal dimming */
}
static uint8_t saved_backlight;
static bool second_armed;    /* [2nd] pressed, waiting for [ON] */
static bool alpha_armed;     /* [ALPHA] pressed, waiting for [ON] */

/* "2nd" / "ALPHA" tag state, to notice when the status bar needs redrawing */
static uint8_t armed_state(void)
{
    return (uint8_t)(second_armed | alpha_armed << 1);
}

/* USB host ("power bank") mode, toggled with [ALPHA][ON]; see usb_host_start */
static bool usb_host_on;
static bool usb_status_dirty;       /* icon needs redrawing */
static uint8_t usb_devices;         /* devices attached to our port */
static bool usb_overcurrent;

/* ---- tiny helpers ------------------------------------------------------ */

static void put2(char *s, uint8_t v)
{
    s[0] = (char)('0' + v / 10);
    s[1] = (char)('0' + v % 10);
}

static char *put_uint(char *s, unsigned int v)
{
    char tmp[8];
    uint8_t n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) *s++ = tmp[--n];
    *s = '\0';
    return s;
}

static uint8_t key_to_digit(uint8_t key)
{
    switch (key) {
        case sk_0: return 0;
        case sk_1: return 1;
        case sk_2: return 2;
        case sk_3: return 3;
        case sk_4: return 4;
        case sk_5: return 5;
        case sk_6: return 6;
        case sk_7: return 7;
        case sk_8: return 8;
        case sk_9: return 9;
        default:   return 0xFF;
    }
}

/*
 * Passcode symbol for a key, or 0xFF if the key can't be part of a passcode
 * ([ENTER], [DEL], [CLEAR], [2nd], [ALPHA]; [ON] isn't a keypad key at all).
 * Digits keep the values 0-9 they always had, so existing passcodes still
 * match; every other key is 0x40 + its scan code, which can't collide.
 */
static uint8_t pin_symbol(uint8_t key)
{
    uint8_t d = key_to_digit(key);
    if (d != 0xFF) return d;
    switch (key) {
        case 0:
        case sk_Enter:
        case sk_Del:
        case sk_Clear:
        case sk_2nd:
        case sk_Alpha:
            return 0xFF;
        default:
            return key <= 0x38 ? (uint8_t)(0x40 + key) : 0xFF;
    }
}

/*
 * Seconds since the program started, from the real-time clock: it stays
 * right however long the CPU sleeps (always-on) or the calculator is off.
 */
static uint8_t last_rtc_sec = 0xFF;
static unsigned int uptime;
static unsigned long uptime_base;

static unsigned long rtc_now(void)
{
    uint8_t s;
    unsigned long t;
    do {                            /* re-read if a second ticked mid-way */
        s = rtc_Seconds;
        t = rtc_Days * 86400ul + rtc_Hours * 3600ul + rtc_Minutes * 60ul + s;
    } while (s != rtc_Seconds);
    return t;
}

static void tick(void)
{
    uint8_t s = rtc_Seconds;
    if (s == last_rtc_sec) return;  /* cheap check on every pass */
    unsigned long now = rtc_now();
    if (last_rtc_sec == 0xFF) uptime_base = now;
    last_rtc_sec = s;
    uptime = (unsigned int)(now - uptime_base);
}

/* ---- settings storage -------------------------------------------------- */

static unsigned int hash_pin(const char *digits, uint8_t len, unsigned int salt)
{
    unsigned int h = lock_hash(&salt, sizeof salt, 0x5A17C3);
    for (unsigned int i = 0; i < HASH_ROUNDS; i++) {
        h = lock_hash(digits, len, h);
        h = lock_hash(&i, sizeof i, h);
    }
    return h;
}

static bool load_settings(void)
{
    uint8_t f = ti_Open(APPVAR_NAME, "r");
    bool ok = false;
    memset(&cfg, 0, sizeof cfg);
    if (f) {
        /* read byte-wise so saves from older versions (shorter) still load */
        size_t got = ti_Read(&cfg, 1, sizeof cfg, f);
        /* saved before the always-on look settings existed (aod_bg = 0 = black
           comes from the memset for saves without it) */
        if (got <= offsetof(settings_t, aod_show)) aod_defaults();
        ok = got >= offsetof(settings_t, always_on) &&
             cfg.magic == SETTINGS_MAGIC &&
             cfg.pin_len >= PIN_MIN && cfg.pin_len <= PIN_MAX;
        ti_Close(f);
    }
    if (cfg.theme >= NUM_THEMES) cfg.theme = 0;
    if (cfg.aod_size >= NUM_AOD_SIZES) cfg.aod_size = 2;
    if (cfg.aod_pos > 2) cfg.aod_pos = 1;
    if (cfg.aod_bright > 2) cfg.aod_bright = 1;
    if (cfg.aod_bg >= NUM_AOD_BGS) cfg.aod_bg = 0;
    cfg.name[NAME_MAX] = '\0';     /* older saves read as "" (memset) */
    if (cfg.font >= NUM_FONTS) cfg.font = FONT_BLOCKY;
    return ok;
}

static void save_settings(void)
{
    uint8_t f = ti_Open(APPVAR_NAME, "w");
    if (!f) return;
    ti_Write(&cfg, sizeof cfg, 1, f);
    ti_SetArchiveStatus(true, f);
    ti_Close(f);
}

/* ---- palette / drawing ------------------------------------------------- */

static uint16_t rgb(const uint8_t c[3])
{
    return gfx_RGBTo1555(c[0], c[1], c[2]);
}

static void apply_theme(void)
{
    static uint16_t pal[NUM_COLORS];
    const theme_t *t = &themes[cfg.theme];

    for (uint8_t i = 0; i < GRAD_COLORS; i++) {
        uint8_t c[3];
        for (uint8_t k = 0; k < 3; k++) {
            int a = t->top[k], b = t->bottom[k];
            c[k] = (uint8_t)(a + (b - a) * i / (GRAD_COLORS - 1));
        }
        pal[i] = rgb(c);
    }
    pal[C_WHITE]  = gfx_RGBTo1555(255, 255, 255);
    pal[C_SOFT]   = gfx_RGBTo1555(200, 210, 225);
    pal[C_ACCENT] = rgb(t->accent);
    pal[C_ERROR]  = gfx_RGBTo1555(255, 80, 80);
    pal[C_OK]     = gfx_RGBTo1555(90, 240, 120);
    pal[C_PANEL]  = gfx_RGBTo1555(t->top[0] / 2, t->top[1] / 2, t->top[2] / 2);
    pal[C_DARK]   = gfx_RGBTo1555(20, 20, 30);
    pal[C_SELECT] = rgb(t->accent);
    pal[C_TAG_2ND]   = gfx_RGBTo1555(90, 220, 255);    /* Ocean's accent */
    pal[C_TAG_ALPHA] = gfx_RGBTo1555(170, 230, 50);
    gfx_SetPalette(pal, sizeof pal, 0);
}

/*
 * Drawing strategy (speed): a whole screen is drawn off-screen and copied in
 * one go (begin_frame/end_frame). After that, each event redraws only the
 * strip of the screen it changed, straight onto the screen: a keypress
 * repaints the passcode box, not all 76,800 pixels.
 */

/* Repaint rows y .. y+h-1 of the background gradient. */
static void draw_bg_band(uint8_t y, uint8_t h)
{
    for (uint8_t end = y + h; y < end; y++) {
        memset(gfx_vbuffer[y], y * GRAD_COLORS / GFX_LCD_HEIGHT, GFX_LCD_WIDTH);
    }
}

static void draw_background(void)
{
    draw_bg_band(0, GFX_LCD_HEIGHT);
}

static void begin_frame(void)
{
    gfx_SetDrawBuffer();
    draw_background();
}

/* Set while the LCD still shows the always-on clock face after waking. */
static bool aod_closing;
static void aod_show_frame(uint8_t *frame);

static void end_frame(void)
{
    if (aod_closing) {
        /* coming back from the clock face: show this frame directly */
        aod_show_frame((uint8_t *)gfx_vbuffer);
    } else {
        gfx_BlitBuffer();           /* copy the finished frame to the screen */
    }
    gfx_SetDrawScreen();            /* later partial updates go straight on */
}

static void text_color(uint8_t c)
{
    gfx_SetTextFGColor(c);
}

static void print_centered(const char *s, int y)
{
    gfx_PrintStringXY(s, (GFX_LCD_WIDTH - (int)gfx_GetStringWidth(s)) / 2, y);
}

/*
 * Text at a fractional scale (num/den), drawn in one colour.
 * graphx only scales text by whole numbers, so the string is drawn once at
 * 1x into a scratch strip, then stretched (nearest neighbour) into the
 * current draw buffer. graphx draws wherever lcd_LpBase points, so pointing
 * it at the scratch strip for a moment is enough.
 */
/*
 * The LCD base registers ignore the low 3 address bits, so the strip must
 * start on an 8-byte boundary; otherwise graphx draws up to 7 bytes before
 * it and corrupts neighbouring variables. Over-allocate and align by hand.
 */
static uint8_t text_scratch_raw[8 * GFX_LCD_WIDTH + 7];

/*
 * Nearest-neighbour source index for each target index: map[i] = i * den /
 * num, built by stepping a quotient/remainder instead of dividing (division
 * is slow on the eZ80, and this used to run for every pixel).
 */
static uint8_t col_map[GFX_LCD_WIDTH];
static uint8_t row_map[GFX_LCD_HEIGHT];

static void build_map(uint8_t *map, int count, unsigned int num, unsigned int den)
{
    unsigned int q = 0, r = 0;
    for (int i = 0; i < count; i++) {
        map[i] = (uint8_t)q;
        r += den;
        while (r >= num) {
            r -= num;
            q++;
        }
    }
}

static uint8_t (*scratch_strip(void))[GFX_LCD_WIDTH]
{
    return (uint8_t (*)[GFX_LCD_WIDTH])(((uint24_t)text_scratch_raw + 7) & ~(uint24_t)7);
}

static void print_scaled(const char *str, int x, int y, uint8_t num, uint8_t den,
                         uint8_t color)
{
    uint24_t draw_target = lcd_LpBase;
    uint8_t (*dest)[GFX_LCD_WIDTH] = gfx_vbuffer;
    uint8_t (*text_scratch)[GFX_LCD_WIDTH] = scratch_strip();

    memset(text_scratch, 0, 8 * GFX_LCD_WIDTH);
    lcd_LpBase = (uint24_t)text_scratch;
    gfx_SetTextScale(1, 1);
    gfx_SetTextFGColor(1);
    gfx_PrintStringXY(str, 0, 0);           /* <= 20 chars: fits in 160 px */
    lcd_LpBase = draw_target;

    int w = (int)(gfx_GetStringWidth(str) * num / den);
    int h = 8 * num / den;
    /* clip to the screen so nothing is ever written outside the buffer */
    int c0 = x < 0 ? -x : 0, c1 = x + w > GFX_LCD_WIDTH ? GFX_LCD_WIDTH - x : w;
    int r0 = y < 0 ? -y : 0, r1 = y + h > GFX_LCD_HEIGHT ? GFX_LCD_HEIGHT - y : h;
    if (c1 <= c0 || r1 <= r0) return;
    build_map(col_map, c1, num, den);
    build_map(row_map, r1, num, den);
    for (int r = r0; r < r1; r++) {
        const uint8_t *src = text_scratch[row_map[r]];
        uint8_t *row = dest[y + r] + x;
        for (int c = c0; c < c1; c++) {
            if (src[col_map[c]]) row[c] = color;
        }
    }
}

/* Width of str at scale num/den. */
static unsigned int scaled_width(const char *str, uint8_t num, uint8_t den)
{
    gfx_SetTextScale(1, 1);
    return gfx_GetStringWidth(str) * num / den;
}

/* ---- AM/PM lettering ---------------------------------------------------- */

/*
 * AM/PM lettering: letters drawn as lines on a
 * 4x6 grid (x 0-4, y 0-6 from the top of the capitals; 7 dips below the
 * baseline). Each glyph is a polyline; PEN_UP starts a new stroke, and a
 * point repeated draws a dot. Lowercase letters are drawn as small capitals
 * (the capital at 2/3 height). Stroke thickness grows with the size.
 */
#define PEN_UP 0xFF

typedef struct {
    char c;
    uint8_t w;                  /* width in grid units */
    uint8_t len;
    const uint8_t *pts;
} vglyph_t;

#define G(name, ...) static const uint8_t name[] = { __VA_ARGS__ }
G(vA, 0,6, 2,0, 4,6, PEN_UP, 1,4, 3,4);
G(vM, 0,6, 0,0, 2,3, 4,0, 4,6);
G(vP, 0,6, 0,0, 3,0, 4,1, 4,2, 3,3, 0,3);
#undef G

/* Only AM/PM is drawn in this lettering now; anything else shows as M. */
#define VG(ch, w, name) { ch, w, sizeof name, name }
static const vglyph_t vglyphs[] = {
    VG('M', 4, vM),                         /* first: the fallback */
    VG('A', 4, vA), VG('P', 4, vP),
};
#undef VG

static const vglyph_t *vglyph(char c, bool *small)
{
    *small = c >= 'a' && c <= 'z';
    if (*small) c -= 'a' - 'A';
    for (uint8_t i = 0; i < sizeof vglyphs / sizeof vglyphs[0]; i++) {
        if (vglyphs[i].c == c) return &vglyphs[i];
    }
    return &vglyphs[0];
}

/*
 * Stroke thickness for capitals ch pixels tall: 13 px -> 2, 16-18 -> 3,
 * 19-23 -> 4, then capped at 5 so large text (the clock) keeps a light look.
 */
static int line_stroke(int ch)
{
    int t = ch * 4 / 19;
    if (t > 5) t = 5;
    return t < 1 ? 1 : t;
}

/* Space between letters: 1.5 grid units, at least the stroke + 2 px. */
static int line_gap(int ch)
{
    int gap = ch / 4;
    int min = line_stroke(ch) + 2;
    return gap < min ? min : gap;
}

/*
 * A stroke t pixels thick: t parallel lines (stacked across the line's
 * direction; both ways for diagonals) and a t x t square at each end so
 * corners join cleanly. Far fewer lines than dragging a t x t pen.
 */
static void stroke(int x0, int y0, int x1, int y1, int t)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int dy = y1 > y0 ? y1 - y0 : y0 - y1;
    for (int o = 0; o < t; o++) {
        if (dx >= dy || dy < 2 * dx) gfx_Line(x0, y0 + o, x1, y1 + o);
        if (dy > dx || dx < 2 * dy) gfx_Line(x0 + o, y0, x1 + o, y1);
    }
    gfx_FillRectangle(x0, y0, t, t);
    gfx_FillRectangle(x1, y1, t, t);
}

/*
 * Lay out str with the top of its capitals at (x, ytop), capitals ch px tall,
 * drawing it if draw is set. Returns the width (strokes included). Measuring
 * and drawing share this loop so they can't disagree.
 */
static int line_text(const char *str, int x, int ytop, int ch, uint8_t color, bool draw)
{
    int t = line_stroke(ch), inner = ch - (t - 1);  /* strokes stay inside ch */
    int x0 = x;
    if (draw) gfx_SetColor(color);
    for (const char *p = str; *p; p++) {
        bool small;
        const vglyph_t *g = vglyph(*p, &small);
        int gh = small ? inner * 2 / 3 : inner;
        int gy = ytop + inner - gh;                 /* small caps sit on the baseline */
        bool pen = false;
        int px = 0, py = 0;
        for (uint8_t k = 0; draw && k < g->len; ) {
            if (g->pts[k] == PEN_UP) {
                pen = false;
                k++;
                continue;
            }
            int nx = x + g->pts[k] * gh / 6, ny = gy + g->pts[k + 1] * gh / 6;
            if (pen) stroke(px, py, nx, ny, t);
            pen = true;
            px = nx;
            py = ny;
            k += 2;
        }
        x += g->w * gh / 6;
        if (p[1]) x += line_gap(ch);
    }
    return x - x0 + t - 1;
}

static int line_width(const char *str, int ch)
{
    return line_text(str, 0, 0, ch, 0, false);
}

static void line_draw(const char *str, int x, int ytop, int ch, uint8_t color)
{
    line_text(str, x, ytop, ch, color, true);
}

/* AM/PM: always in the line font; h is the capitals' height in pixels. */
static int ampm_width(int h)
{
    return line_width("AM", h);
}

static void draw_ampm(const char *suffix, int x, int y, int h, uint8_t color)
{
    line_draw(suffix, x, y, h, color);
}

#if !LOCK_LITE

/* ---- the calculator's own font ("Standard") --------------------------- */

/*
 * TI's small OS font (the proportional one in the status bar) lives in ROM,
 * but the OS can only draw it into its own 16 bpp screen. So at startup,
 * before graphx takes over the LCD, each character is drawn by the OS into
 * video memory and read back into this cache (uninitialised RAM: it doesn't
 * add to the program's size). Glyphs up to 16 px wide, bit 15 = leftmost.
 */
#define SF_MAX_H 16
static uint16_t sf_rows[95][SF_MAX_H];
static uint8_t sf_adv[95];
static uint8_t sf_h;                /* cell height */
static uint8_t sf_top;              /* first row of the digits' ink */
static uint8_t sf_digit_h;          /* height of the digits' ink (0 = not captured) */

static void std_font_capture(void)
{
    volatile uint16_t *vram = (volatile uint16_t *)lcd_Ram;
    font_t *old_font = os_FontGetID();
    uint16_t old_fg = os_DrawFGColor, old_bg = os_DrawBGColor;

    os_FontSelect(os_SmallFont);
    os_DrawFGColor = 0x0000;
    os_DrawBGColor = 0xFFFF;
    unsigned int h = os_FontGetHeight();
    sf_h = (uint8_t)(h > SF_MAX_H ? SF_MAX_H : h);

    for (uint8_t i = 0; i < 95; i++) {
        char s[2] = { (char)(32 + i), '\0' };
        unsigned int w = os_FontGetWidth(s);
        if (w > 16) w = 16;
        sf_adv[i] = (uint8_t)w;
        os_FontDrawText(s, 0, 0);
        for (uint8_t r = 0; r < sf_h; r++) {
            uint16_t bits = 0;
            for (uint8_t x = 0; x < w; x++) {
                if (vram[r * GFX_LCD_WIDTH + x] != 0xFFFF) bits |= 0x8000 >> x;
            }
            sf_rows[i][r] = bits;
        }
    }

    os_DrawFGColor = old_fg;
    os_DrawBGColor = old_bg;
    os_FontSelect(old_font);

    /* size everything from the digit '0': its ink rows */
    const uint16_t *zero = sf_rows['0' - 32];
    int top = -1, bottom = -1;
    for (uint8_t r = 0; r < sf_h; r++) {
        if (zero[r]) {
            if (top < 0) top = r;
            bottom = r;
        }
    }
    if (top >= 0) {
        sf_top = (uint8_t)top;
        sf_digit_h = (uint8_t)(bottom - top + 1);
    }
}

static bool std_font_ready(void)
{
    return cfg.font == FONT_STANDARD && sf_digit_h;
}

static uint8_t sf_index(char c)
{
    return (c < 32 || c > 126) ? '?' - 32 : (uint8_t)(c - 32);
}

/*
 * Scale so the digits' ink is 7/8 of the cell, like the blocky font: one
 * source row is num/den target rows.
 */
static int std_width(const char *str, int h)
{
    unsigned int adv = 0;
    for (const char *p = str; *p; p++) adv += sf_adv[sf_index(*p)];
    return (int)(adv * 7u * h / (8u * sf_digit_h));
}

static void std_draw(const char *str, int x, int y, int h, uint8_t color)
{
    uint8_t (*dest)[GFX_LCD_WIDTH] = gfx_vbuffer;
    const unsigned int num = 7u * h, den = 8u * sf_digit_h;
    int y0 = y - (int)(sf_top * num / den);     /* digits' ink starts at y */
    int rows = (int)(sf_h * num / den);
    unsigned int pen = 0;                        /* in source pixels */

    if (rows > GFX_LCD_HEIGHT) rows = GFX_LCD_HEIGHT;
    build_map(row_map, rows, num, den);         /* no division per pixel */
    build_map(col_map, GFX_LCD_WIDTH, num, den);
    for (const char *p = str; *p; p++) {
        uint8_t i = sf_index(*p);
        int gx = x + (int)(pen * num / den);
        int gw = (int)((pen + sf_adv[i]) * num / den) - (int)(pen * num / den);
        if (gw > GFX_LCD_WIDTH) gw = GFX_LCD_WIDTH;
        for (int dy = 0; dy < rows; dy++) {
            int yy = y0 + dy;
            if (yy < 0 || yy >= GFX_LCD_HEIGHT) continue;
            uint16_t bits = sf_rows[i][row_map[dy]];
            if (!bits) continue;
            for (int dx = 0; dx < gw; dx++) {
                if (bits & (0x8000 >> col_map[dx])) {
                    int xx = gx + dx;
                    if (xx >= 0 && xx < GFX_LCD_WIDTH) dest[yy][xx] = color;
                }
            }
        }
        pen += sf_adv[i];
    }
}

#else   /* Lock-Lite: blocky font only */

static bool std_font_ready(void) { return false; }
static int std_width(const char *str, int h) { (void)str; (void)h; return 0; }
static void std_draw(const char *str, int x, int y, int h, uint8_t color)
{
    (void)str; (void)x; (void)y; (void)h; (void)color;
}

#endif

/* ---- display text (Font setting) --------------------------------------- */

/*
 * The big text (clock, name, date) in the chosen font: graphx's blocky font
 * scaled, or the calculator's own font. Heights are cell heights in pixels
 * (8 per 1x); the digits take the top 7/8 in both fonts.
 */
static int text_width(const char *str, int h)
{
    if (std_font_ready()) return std_width(str, h);
    return (int)scaled_width(str, (uint8_t)h, 8);
}

/* Row (from the top of the cell) where the digits end. */
static int text_baseline(int h)
{
    return h * 7 / 8;
}

/* Draw str with the top-left of its cell at (x, y), h pixels tall. */
static void text_draw(const char *str, int x, int y, int h, uint8_t color)
{
    if (std_font_ready()) std_draw(str, x, y, h, color);
    else print_scaled(str, x, y, (uint8_t)h, 8, color);
}

static void text_draw_centered(const char *str, int y, int h, uint8_t color)
{
    text_draw(str, (GFX_LCD_WIDTH - text_width(str, h)) / 2, y, h, color);
}

/* The first of the given heights (largest first) at which str fits the width. */
static int fit_height(const char *str, const uint8_t *heights, uint8_t count)
{
    for (uint8_t i = 0; i < count; i++) {
        if (text_width(str, heights[i]) <= GFX_LCD_WIDTH - 8) return heights[i];
    }
    return 8;
}

static const char *const month_names[] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
};
static const char *const day_names[] = {
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"
};

static uint8_t weekday(uint16_t y, uint8_t m, uint8_t d)
{
    static const uint8_t t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y--;
    return (uint8_t)((y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7);
}

/*
 * Charging state: cheap reads, done every time the battery is drawn.
 *
 * Battery level: the OS keeps os_BatteryStatus fresh only while no program
 * runs, so during a long lock it goes stale. The program measures it itself
 * with boot_GetBatteryStatus, not too often: measuring the voltage
 * reconfigures the power and GPIO ports (00h, 07h, 09h, 0Ah), which only the
 * OS's background charger code puts back, and right after a measurement the
 * charging inputs may be slow to update. (A program can't fix the ports
 * itself: any OUT to them from program code resets the calculator.) So:
 *   - at startup, the OS's reading (fresh: the OS just had control);
 *   - a measurement whenever a cable is plugged in or pulled out;
 *   - then every BATT_CHARGE_SECONDS while on external power (the level
 *     climbs) and every BATT_MEASURE_SECONDS on battery;
 *   - each reading is written back to os_BatteryStatus for the OS.
 */
#define BATT_MEASURE_SECONDS 300
#define BATT_CHARGE_SECONDS  60

static uint8_t batt_level = 0xFF;   /* 0..4; 0xFF = not read yet */
static unsigned int batt_time;      /* uptime of the last reading */

/* Bit 0 = external power present (port 0Fh bit 6), bit 1 = charger active. */
static uint8_t power_bits(void)
{
    return (boot_USBSelfPowered() ? 1 : 0) | (boot_BatteryCharging() ? 2 : 0);
}

/*
 * Like the OS's status bar: charging = charger active while external power is
 * present. Note: while a program runs, the hardware only refreshes these
 * bits about every 1.5 minutes (the OS code that normally keeps them current
 * isn't running), so the icon follows the cable with that delay.
 */
static bool is_charging(uint8_t bits)
{
    return bits == 3;
}

/*
 * True when any power bit changed since the last call (cable plugged in or
 * pulled out). Screens call it every loop and redraw the battery right away.
 */
static bool power_changed(void)
{
    static uint8_t last = 0xFF;
    uint8_t now = power_bits();
    if (now == last) return false;
    bool first = last == 0xFF;
    last = now;
    return !first;
}

static uint8_t battery_level(uint8_t bits)
{
    static uint8_t last_bits;
    if (batt_level == 0xFF) {
        batt_level = os_BatteryStatus;          /* fresh at startup */
        batt_time = uptime;
        last_bits = bits;
    } else if (bits != last_bits ||
               uptime - batt_time >= (bits ? BATT_CHARGE_SECONDS : BATT_MEASURE_SECONDS)) {
        batt_level = boot_GetBatteryStatus();
        os_BatteryStatus = batt_level;
        batt_time = uptime;
        last_bits = bits;
    }
    return batt_level > 4 ? 4 : batt_level;
}

/* Lightning bolt, 8 x 12 pixel art (bit 7 = leftmost), top-left at (x, y).
   The bottom half is the top half rotated 180 degrees; each end is a single
   pixel. */
static void draw_bolt(int x, int y, uint8_t color)
{
    static const uint8_t rows[12] = {
        0x02,   /* ......#. */
        0x06,   /* .....##. */
        0x0E,   /* ....###. */
        0x1C,   /* ...###.. */
        0x3C,   /* ..####.. */
        0x7F,   /* .####### */
        0xFE,   /* #######. */
        0x3C,   /* ..####.. */
        0x38,   /* ..###... */
        0x70,   /* .###.... */
        0x60,   /* .##..... */
        0x40,   /* .#...... */
    };
    gfx_SetColor(color);
    for (uint8_t r = 0; r < sizeof rows; r++) {
        for (uint8_t c = 0; c < 8; c++) {
            if (rows[r] & (0x80 >> c)) gfx_SetPixel(x + c, y + r);
        }
    }
}

static void draw_battery(int x, int y)
{
    uint8_t bits = power_bits();
    bool charging = is_charging(bits);
    uint8_t level = battery_level(bits);
    uint8_t fill = level <= 1 ? C_ERROR : C_WHITE;

    gfx_SetColor(C_WHITE);
    gfx_Rectangle_NoClip(x, y, 22, 11);
    gfx_FillRectangle_NoClip(x + 22, y + 3, 2, 5);
    if (level) {
        gfx_SetColor(fill);
        gfx_FillRectangle_NoClip(x + 2, y + 2, level * 18 / 4, 7);
    }
    /* 3 px gaps: USB icon (charging spot) | bolt | battery */
    if (charging) draw_bolt(x - 11, y - 1, C_OK);
}

/* "Monday, Dec 7" */
static void format_date(char *buf)
{
    uint8_t day, month;
    uint16_t year;

    boot_GetDate(&day, &month, &year);
    if (month < 1 || month > 12) month = 1;

    char *p = buf;
    strcpy(p, day_names[weekday(year, month, day)]);
    p += strlen(p);
    *p++ = ',';
    *p++ = ' ';
    strcpy(p, month_names[month - 1]);
    p += 3;
    *p++ = ' ';
    put_uint(p, day);
}

/* USB icon colour: what the power-bank port is doing. */
static uint8_t usb_icon_color(void)
{
    if (usb_overcurrent) return C_ERROR;                    /* device drew too much */
    if (usb_GetRole() & USB_ROLE_DEVICE) return C_SOFT;     /* no OTG adapter: no power out */
    return usb_devices ? C_OK : C_WHITE;                    /* powering / waiting */
}

/* The USB trident, 17 x 11, top-left at (x, y). */
static void draw_usb_icon(int x, int y, uint8_t color)
{
    gfx_SetColor(color);
    gfx_FillRectangle_NoClip(x, y + 4, 3, 3);              /* plug end */
    gfx_HorizLine_NoClip(x + 2, y + 5, 12);                 /* stem */
    gfx_FillTriangle_NoClip(x + 13, y + 2, x + 16, y + 5, x + 13, y + 8);
    gfx_Line_NoClip(x + 5, y + 5, x + 8, y + 1);            /* upper branch */
    gfx_HorizLine_NoClip(x + 8, y + 1, 3);
    gfx_FillRectangle_NoClip(x + 10, y, 3, 3);              /* square end */
    gfx_Line_NoClip(x + 7, y + 5, x + 10, y + 9);           /* lower branch */
    gfx_HorizLine_NoClip(x + 10, y + 9, 2);
    gfx_FillCircle_NoClip(x + 12, y + 9, 1);                /* round end */
}

/*
 * USB icon spot: right next to the battery, or further left while charging
 * so the lightning bolt fits between them.
 */
#define USB_ICON_X_CHARGING (GFX_LCD_WIDTH - 63)    /* 257-273, 3 px before the bolt */
#define USB_ICON_X_NEXT     (GFX_LCD_WIDTH - 52)    /* 268-284, 3 px before the battery */

static int usb_icon_x(void)
{
    return is_charging(power_bits()) ? USB_ICON_X_CHARGING : USB_ICON_X_NEXT;
}

static void draw_status_bar(void)
{
    char buf[32];

    format_date(buf);
    draw_bg_band(0, 22);
    gfx_SetTextScale(1, 1);
    text_color(C_WHITE);
    gfx_PrintStringXY(buf, 8, 8);
    draw_battery(GFX_LCD_WIDTH - 32, 6);
    if (usb_host_on) draw_usb_icon(usb_icon_x(), 6, usb_icon_color());
    const char *tag = second_armed ? "2nd" : alpha_armed ? "ALPHA" : NULL;
    if (tag) {
        int w = (int)strlen(tag) * 8 + 4;
        int tx = USB_ICON_X_CHARGING - 4 - w;   /* ends left of the icons */
        gfx_SetColor(second_armed ? C_TAG_2ND : C_TAG_ALPHA);
        gfx_FillRectangle_NoClip(tx, 5, w, 13);
        text_color(C_DARK);
        gfx_PrintStringXY(tag, tx + 2, 8);
    }
}

/* "9:41" or "21:41"; *suffix gets "AM"/"PM" in 12-hour mode, else NULL. */
static void format_time(char *buf, const char **suffix)
{
    uint8_t s, m, h;

    *suffix = NULL;
    boot_GetTime(&s, &m, &h);
    if (!cfg.clock24) {
        *suffix = h >= 12 ? "PM" : "AM";
        h %= 12;
        if (h == 0) h = 12;
    }
    if (h >= 10 || cfg.clock24) {
        put2(buf, h);
        buf[2] = ':';
        put2(buf + 3, m);
        buf[5] = '\0';
    } else {
        buf[0] = (char)('0' + h);
        buf[1] = ':';
        put2(buf + 2, m);
        buf[4] = '\0';
    }
}

#define LOCK_CLOCK_SCALE  6     /* lock screen clock: rows 30-77 */
#define LOCK_SUFFIX_H     18    /* AM/PM letter height in pixels */
#define AMPM_GAP          6     /* clear space between the clock and AM/PM */

static void draw_clock(int y)
{
    char buf[8];
    const char *suffix;

    format_time(buf, &suffix);

    /* clock centred on the screen; AM/PM to its right, on the digits' baseline */
    const int h = 8 * LOCK_CLOCK_SCALE;
    int w = text_width(buf, h);
    int x = (GFX_LCD_WIDTH - w) / 2;
    text_draw(buf, x, y, h, C_WHITE);
    if (suffix) {
        draw_ampm(suffix, x + w + AMPM_GAP, y + text_baseline(h) - LOCK_SUFFIX_H,
                  LOCK_SUFFIX_H, C_SOFT);
    }
}

/*
 * Padlock icon. The shackle is the top half of a ring (radius 9-12) plus two
 * legs down into the body. lift > 0 raises it (unlock animation): the right
 * leg stays in the body and the left one comes out, leaving a gap, like an
 * open padlock. (Drawing whole circles showed a closed loop when raised.)
 */
static void draw_padlock(int cx, int cy, uint8_t color, uint8_t lift)
{
    int acy = cy - lift;                    /* centre of the arc */

    gfx_SetColor(color);
    /* the arc: per row, the columns with 72 <= dx^2 + dy^2 <= 156, drawn as
       two mirrored spans */
    for (int dy = -12; dy <= 0; dy++) {
        int dy2 = dy * dy, in = 0, out = 12;
        while (in * in + dy2 < 72) in++;
        while (out * out + dy2 > 156) out--;
        if (in > out) continue;
        gfx_HorizLine(cx - out, acy + dy, out - in + 1);
        gfx_HorizLine(cx + in, acy + dy, out - in + 1);
    }
    if (lift) {
        int gap = lift < 5 ? lift : 5;      /* how far the left leg is out */
        gfx_FillRectangle(cx + 9, acy, 4, lift);            /* right: into the body */
        if (lift > gap) gfx_FillRectangle(cx - 12, acy, 4, lift - gap);
    }
    gfx_FillRectangle(cx - 16, cy, 33, 24);
    gfx_SetColor(C_DARK);
    gfx_FillCircle(cx, cy + 9, 3);
    gfx_FillRectangle(cx - 1, cy + 10, 3, 8);
}

/*
 * Passcode field: a box with one dot per digit typed. It never shows how
 * long the real passcode is. xoff shifts it sideways (shake animation).
 */
static void draw_field(uint8_t typed, int y, int xoff, uint8_t color)
{
    const int w = 224, h = 28, spacing = 13;
    int x = (GFX_LCD_WIDTH - w) / 2 + xoff;
    uint8_t border = color == C_WHITE ? C_ACCENT : color;

    gfx_SetColor(C_PANEL);
    gfx_FillRectangle(x, y, w, h);
    gfx_SetColor(border);
    gfx_Rectangle(x, y, w, h);
    gfx_Rectangle(x + 1, y + 1, w - 2, h - 2);

    if (!typed) {
        text_color(C_SOFT);
        gfx_PrintStringXY("Passcode", x + 10, y + 10);
        return;
    }
    gfx_SetColor(color);
    int dx = x + (w - (typed - 1) * spacing) / 2;
    for (uint8_t i = 0; i < typed; i++, dx += spacing) {
        gfx_FillCircle(dx, y + h / 2, 4);
    }
}

/* ---- idle dimming and power-off -------------------------------------- */

static unsigned int last_input;     /* uptime of the last key press */
static bool dimmed;

static void aod_exit(void);
static bool aod_active;

static void undim(void)
{
    if (aod_active) {
        /* leaving the clock face: full brightness comes back together with
           the next picture (aod_show_frame / aod_restore_lcd), not before it
           has been drawn */
        aod_exit();
    } else {
        lcd_BacklightLevel = saved_backlight;
    }
    dimmed = false;
}

/*
 * Dim the backlight while idle. The CPU stays at 48 MHz: the LCD controller
 * reads the frame buffer over the same bus, and at 6 MHz it can't keep up,
 * which garbles the picture. lock_power_off slows the CPU once the LCD is off.
 */
static void dim(void)
{
    /* two thirds of the way from the user's brightness to the darkest */
    lcd_BacklightLevel = (uint8_t)(saved_backlight + (255 - saved_backlight) * 2 / 3);
    dimmed = true;
}

/*
 * Low-power always-on view. With Always-On Display, a dimmed lock screen
 * becomes a plain clock face shown in the LCD's 1 bpp mode. The LCD then
 * reads 9.6 KB per frame instead of 76.8 KB, which leaves enough bus time to
 * run the CPU at 6 MHz without garbling the picture.
 */
static uint24_t aod_saved_control;

#define LCD_BPP_MASK  0x0E          /* lcd_Control bits 1-3 */
#define LCD_1BPP      0x00

/* Draw the clock face into the hidden buffer, pack it to 1 bpp, show it. */
#define LCD_INT_LNBU 0x04           /* base address taken for the next frame */

/*
 * Point the LCD at frame and wait until it has picked it up: that happens at
 * the start of a refresh, so changes made right after (bpp, palette) apply
 * to whole frames instead of tearing one. A timeout guards the wait.
 */
static void lcd_show_synced(uint8_t *frame)
{
    lcd_IntAcknowledge = LCD_INT_LNBU;
    lcd_UpBase = (uint24_t)frame;
    /* a refresh is 1/60 s; give up after roughly two, so a missed flag can
       never hold things up */
    for (uint24_t i = 0; i < 40000 && !(lcd_IntStatus & LCD_INT_LNBU); i++) ;
}

/* Draw the clock face into the hidden buffer, packed to 1 bpp. */
static uint8_t *aod_render(void)
{
    char buf[32];
    const char *suffix;
    uint8_t half = aod_sizes[cfg.aod_size];     /* clock scale x2 */
    bool show_date = cfg.aod_show & AOD_SHOW_DATE;
    bool show_batt = cfg.aod_show & AOD_SHOW_BATTERY;
    bool show_lock = cfg.aod_show & AOD_SHOW_LOCKED;
    bool show_name = cfg.name[0] && !(cfg.aod_show & AOD_HIDE_NAME);

    gfx_SetDrawBuffer();            /* whichever buffer isn't on screen */
    uint8_t *frame = (uint8_t *)gfx_vbuffer;
    memset(frame, 0, GFX_LCD_WIDTH * GFX_LCD_HEIGHT);
    gfx_SetTextFGColor(1);          /* any non-zero index packs to a 1 bit */

    /*
     * Battery and "Locked" have fixed spots (top-right corner, bottom line).
     * The clock and date form a block placed top / middle / bottom between.
     */
    if (show_batt) {
        /* same spot as the lock screen's status bar; packs to the 1 bit */
        draw_battery(GFX_LCD_WIDTH - 32, 6);
    }
    if (usb_host_on) draw_usb_icon(usb_icon_x(), 6, 1);   /* packs to the 1 bit */
    if (show_lock) {
        print_centered("Locked", GFX_LCD_HEIGHT - 18);
    }

    /* name at 24 px (3x), stepping down for long names so it fits the width */
    static const uint8_t name_heights[] = { 24, 16, 12, 8 };
    int name_h = show_name ? fit_height(cfg.name, name_heights, sizeof name_heights) : 0;

    /* largest clock size up to the setting that fits the screen width */
    /*
     * AM/PM scales with the clock: 3/8 of its height, drawn thin. The size
     * doesn't depend on the clock mode: it's checked against the widest case,
     * a 5-character time plus AM/PM (the table already fits; this is a guard).
     */
    format_time(buf, &suffix);
    int suffix_h = 3 * half / 2;            /* clock height is 4 * half */
    while (half > 2 && text_width("12:00", 4 * half) + AMPM_GAP + ampm_width(3 * half / 2) >
                       GFX_LCD_WIDTH - 8) {
        half--;
        suffix_h = 3 * half / 2;
    }
    int suffix_w = suffix ? AMPM_GAP + ampm_width(suffix_h) : 0;
    int clock_h = 8 * half / 2;

    int h = clock_h;
    if (show_date) h += 12 + 12;            /* date at 1.5x: 12 px tall */
    if (show_name) h += 12 + name_h;
    int y = cfg.aod_pos == 0 ? 28 :
            cfg.aod_pos == 2 ? GFX_LCD_HEIGHT - 30 - h :
            (GFX_LCD_HEIGHT - h) / 2;

    int w = text_width(buf, clock_h);
    int x = (GFX_LCD_WIDTH - w - suffix_w) / 2;
    text_draw(buf, x, y, clock_h, 1);
    if (suffix) {
        draw_ampm(suffix, x + w + AMPM_GAP, y + text_baseline(clock_h) - suffix_h, suffix_h, 1);
    }
    gfx_SetTextScale(1, 1);
    gfx_SetTextFGColor(1);
    y += clock_h;

    if (show_date) {
        format_date(buf);
        text_draw_centered(buf, y + 12, 12, 1);          /* 1.5x */
        y += 12 + 12;
    }
    gfx_SetTextFGColor(1);
    if (show_name) {
        text_draw_centered(cfg.name, y + 12, name_h, 1);
    }

    lock_pack_1bpp(frame);
    return frame;
}

/* Redraw the clock face (already in 1 bpp mode). */
static void aod_show(void)
{
    lcd_UpBase = (uint24_t)aod_render();    /* takes effect at the next frame */
}

static void aod_enter(void)
{
    static const uint8_t toward_dark[] = { 1, 2, 5 };   /* out of 3, 3, 6 */
    static const uint8_t out_of[] = { 3, 3, 6 };
    const uint8_t *bg = cfg.aod_bg == 1 ? themes[cfg.theme].top : aod_bgs[cfg.aod_bg].bg;

    aod_saved_control = lcd_Control;
    uint8_t *frame = aod_render();          /* off-screen; lock screen still showing */
    /* switch in one step at the start of a refresh: frame, 1 bpp, colours */
    lcd_show_synced(frame);
    lcd_Control = (aod_saved_control & ~LCD_BPP_MASK) | LCD_1BPP;
    lcd_Palette[0] = gfx_RGBTo1555(bg[0], bg[1], bg[2]);     /* background */
    lcd_Palette[1] = gfx_RGBTo1555(255, 255, 255);           /* text: white */
    lcd_BacklightLevel = (uint8_t)(saved_backlight + (255 - saved_backlight) *
                         toward_dark[cfg.aod_bright] / out_of[cfg.aod_bright]);
    /* safe now: LCD needs 1/8 the bandwidth. Not while the USB host is
       running: its driver needs the CPU at full speed. */
    if (!usb_host_on) boot_Set6MHzModeI();
    aod_active = true;
}

/* Switch the LCD back to 8 bpp now, blank until something is drawn. */
static void aod_restore_lcd(void)
{
    memset(lcd_Ram, 0, GFX_LCD_WIDTH * GFX_LCD_HEIGHT);
    lcd_UpBase = (uint24_t)lcd_Ram;
    lcd_Control = aod_saved_control;
    apply_theme();                  /* palette entries 0 and 1 were changed */
    lcd_BacklightLevel = saved_backlight;
    aod_closing = false;
}

/* Show a finished 8 bpp frame in place of the clock face, in one step. */
static void aod_show_frame(uint8_t *frame)
{
    lcd_show_synced(frame);
    /* now, at the start of a frame: back to 8 bpp, the theme colours and full
       brightness, all together */
    lcd_Control = aod_saved_control;
    apply_theme();
    lcd_BacklightLevel = saved_backlight;
    aod_closing = false;
}

/*
 * Leaving the clock face: it stays up until the next full screen has been
 * drawn off-screen, then end_frame switches straight to it (no blank or
 * half-drawn frames in between). Every place the clock face can be left from
 * draws a full screen next; power_off and the exit path restore it directly.
 */
static void aod_exit(void)
{
    boot_Set48MHzModeI();           /* full speed before going back to 8 bpp */
    aod_active = false;
    aod_closing = true;
}

/*
 * Always-on: sleep until something happens instead of polling non-stop.
 * The CPU halts until a key is pressed (the keypad in its "any key" mode,
 * which raises an interrupt and needs no scanning), [ON], or the clock's
 * once-a-minute interrupt (time to redraw the face). These go through the
 * OS's interrupt handler, which acknowledges keypad and clock interrupts like
 * any source it has no special use for; everything is restored afterwards.
 */
static void aod_sleep(void)
{
    uint24_t int_mask = int_EnableConfig;
    uint8_t kb_cfg = kb_Config, kb_int = kb_EnableInt, rtc_ctl = rtc_Control;

    int_Disable();
    kb_EnableInt = KB_MODE_1_PRESS;
    kb_IntAcknowledge = KB_MODE_1_PRESS;
    kb_SetMode(MODE_1_INDISCRIMINATE);
    rtc_IntAcknowledge = RTC_MIN_INT;
    rtc_Control = rtc_ctl | RTC_MIN_INT_SOURCE;
    int_Acknowledge = INT_ON | INT_KEYBOARD | INT_RTC;
    int_EnableConfig = INT_ON | INT_KEYBOARD | INT_RTC;

    if (!kb_On) lock_wait_irq();    /* ei; halt; di */

    rtc_Control = rtc_ctl;
    rtc_IntAcknowledge = RTC_MIN_INT;
    kb_Config = kb_cfg;
    kb_EnableInt = kb_int;
    kb_IntAcknowledge = KB_MODE_1_PRESS;
    int_EnableConfig = int_mask;
    int_Acknowledge = INT_KEYBOARD | INT_RTC;
    int_Enable();
}

/* ---- USB host ("power bank") mode -------------------------------------- */

/*
 * [ALPHA][ON] starts usbdrvce. With an OTG adapter (micro-A end) in the
 * calculator, it becomes the USB host and puts 5 V on the port, so a device
 * plugged in draws power from the calculator's battery. Devices aren't
 * enumerated: the port just stays powered. With an ordinary cable (to a
 * computer or charger) the calculator is the device and gives no power; the
 * icon turns grey to show that.
 */
static usb_error_t usb_event(usb_event_t event, void *event_data,
                             usb_callback_data_t *data)
{
    (void)event_data;
    (void)data;
    switch (event) {
        case USB_DEVICE_CONNECTED_EVENT:
            usb_devices++;
            break;
        case USB_DEVICE_DISCONNECTED_EVENT:
            if (usb_devices) usb_devices--;
            break;
        case USB_DEVICE_OVERCURRENT_ACTIVATED_EVENT:
            usb_overcurrent = true;
            break;
        case USB_DEVICE_OVERCURRENT_DEACTIVATED_EVENT:
            usb_overcurrent = false;
            break;
        case USB_ROLE_CHANGED_EVENT:
            usb_devices = 0;
            break;
        default:
            return USB_SUCCESS;
    }
    usb_status_dirty = true;
    return USB_SUCCESS;
}

static void usb_host_start(void)
{
    usb_devices = 0;
    usb_overcurrent = false;
    /*
     * The library's default memory (the OS's application heap area). Not
     * USB_USE_C_HEAP: that one is only safe if the program's own memory is
     * moved to end at 0xD10000, and otherwise the driver overwrites the
     * program's variables (which froze the calculator).
     */
    usb_Init(usb_event, NULL, NULL, USB_DEFAULT_INIT_FLAGS);
    usb_host_on = true;             /* usb_Cleanup is due even if Init failed */
    usb_status_dirty = true;
}

static void usb_host_stop(void)
{
    usb_Cleanup();
    usb_host_on = false;
    usb_status_dirty = true;
}

/* Turn the calculator "off" until [ON] is pressed (see lowlevel.asm). */
static void power_off(void)
{
    bool host = usb_host_on;
    second_armed = alpha_armed = false;
    undim();                        /* lock_power_off restores this level */
    if (aod_closing) aod_restore_lcd();     /* don't turn off mid-handoff */
    if (host) usb_host_stop();      /* the CPU halts while off: pause it */
    /* nothing needs the keypad scanned or the timers running while off
       ([ON] isn't part of the keypad matrix) */
    uint8_t kb_mode = kb_GetMode();
    uint16_t timers = timer_Control;
    kb_SetMode(MODE_0_IDLE);
    timer_Control = timers & ~(TIMER1_ENABLE | TIMER2_ENABLE | TIMER3_ENABLE);
    lock_power_off();               /* returns when ON is pressed again */
    timer_Control = timers;
    kb_SetMode(kb_mode);
    if (host) usb_host_start();
    apply_theme();                  /* re-send the palette after the LCD restart */
    while (os_GetCSC()) ;           /* drop keys pressed while off */
    tick();
    last_input = uptime;
}

/*
 * [2nd][ON] turns the calculator off. [2nd] toggles like it does in the OS;
 * any other key cancels it.
 */
static bool handle_power(uint8_t key)
{
    if (key == sk_2nd) {
        second_armed = !second_armed;
        alpha_armed = false;
        return false;
    }
    if (key == sk_Alpha) {          /* [ALPHA][ON]: USB host mode (idle_update) */
        alpha_armed = !alpha_armed;
        second_armed = false;
        return false;
    }
    if (key) second_armed = alpha_armed = false;
    if (!second_armed || !kb_On) return false;
    power_off();
    return true;
}

enum {
    IDLE_NONE,      /* nothing happened: handle the key normally */
    IDLE_WOKE,      /* the key only brightened a dimmed screen: ignore it */
    IDLE_POWERED,   /* the calculator was turned off and has just come back on */
    IDLE_ON,        /* [ON] pressed by itself: show the always-on clock face */
};

/*
 * Call once per loop of every screen with the os_GetCSC() result. Handles
 * [2nd][ON], dims after DIM_SECONDS idle and turns off after OFF_SECONDS
 * (unless the always-on display is enabled: then it stays dimmed).
 */
/*
 * Set when [ON] is pressed outside the lock screen: the menu locks, and
 * lock_screen opens straight on the clock face.
 */
static bool aod_requested;

/* Set while lock_screen runs (see the dimming in idle_step). */
static bool on_lock_screen;

/* The clock face was opened with [ON]: it stays up, no auto-off. */
static bool aod_manual;

/* True once per press of [ON] (edge, not level). */
static bool on_pressed(void)
{
    static bool was_down;
    bool down = kb_On;
    bool edge = down && !was_down;
    was_down = down;
    return edge;
}

static uint8_t idle_step(uint8_t key);

/*
 * Status bar needs redrawing: the 2nd/ALPHA tag changed, power or USB state
 * changed, or a new minute (date, battery). Screens collect it with
 * take_status_redraw().
 */
static bool status_redraw;

static bool take_status_redraw(void)
{
    bool r = status_redraw;
    status_redraw = false;
    return r;
}

static uint8_t idle_update(uint8_t key)
{
    static uint8_t checked_sec = 0xFF, shown_min = 0xFF;
    uint8_t armed = armed_state();
    uint8_t ev = idle_step(key);
    if (armed_state() != armed) status_redraw = true;
    if (usb_status_dirty) {
        usb_status_dirty = false;
        status_redraw = true;
    }
    /* the charging inputs only change every ~1.5 min anyway: once a second
       is plenty, and saves two boot calls on every pass of every loop */
    if (rtc_Seconds != checked_sec) {
        checked_sec = rtc_Seconds;
        if (power_changed()) status_redraw = true;
        if (rtc_Minutes != shown_min) {
            if (shown_min != 0xFF) status_redraw = true;
            shown_min = rtc_Minutes;
        }
    }
    return ev;
}

static uint8_t idle_step(uint8_t key)
{
    tick();
    if (usb_host_on) usb_HandleEvents();
    if (handle_power(key)) return IDLE_POWERED;     /* [2nd][ON] */
    if (on_pressed()) {
        last_input = uptime;
        if (alpha_armed) {          /* [ALPHA][ON]: toggle USB host mode */
            alpha_armed = false;
            if (usb_host_on) usb_host_stop();
            else usb_host_start();
            return IDLE_NONE;
        }
        /* [ON] by itself (with [2nd] it was handled just above) */
        return IDLE_ON;
    }
    if (key) {
        last_input = uptime;
        if (dimmed) {
            undim();
            /* [2nd]/[ALPHA] still count, so [2nd][ON] / [ALPHA][ON] work
               from a dimmed screen */
            if (key != sk_2nd && key != sk_Alpha) return IDLE_WOKE;
        }
        return IDLE_NONE;
    }

    unsigned int idle = uptime - last_input;
    /* no auto-off with always-on, or while a clock face opened by [ON] shows */
    if (idle >= OFF_SECONDS && !cfg.always_on && !(aod_active && aod_manual)) {
        power_off();
        return IDLE_POWERED;
    }
    if (!dimmed && idle >= DIM_SECONDS) {
        /* on the lock screen with always-on the clock face comes up in this
           same pass and sets its own brightness when it appears */
        if (on_lock_screen && cfg.always_on) dimmed = true;
        else dim();
    }
    return IDLE_NONE;
}

/* What a screen loop needs to repaint. */
enum {
    R_ALL    = 1 << 0,  /* everything (off-screen, then copied) */
    R_STATUS = 1 << 1,  /* date, battery, 2nd tag */
    R_CLOCK  = 1 << 2,
    R_FIELD  = 1 << 3,  /* passcode box */
    R_MSG    = 1 << 4,  /* message / hint line */
    R_MENU   = 1 << 5,  /* settings list */
};

/* ---- passcode entry ---------------------------------------------------- */

/*
 * Prompt for a new passcode (PIN_MIN-PIN_MAX digits).
 * Returns the length, or 0 if cancelled with [CLEAR] on an empty entry.
 */
static uint8_t prompt_new_pin(const char *title, char *out)
{
    uint8_t n = 0;
    uint8_t redraw = R_ALL;
    const char *hint = "4-16 keys, then [ENTER]";
    bool hint_err = false;

    for (;;) {
        uint8_t key = os_GetCSC();
        uint8_t d = pin_symbol(key);

        uint8_t ev = idle_update(key);
        if (take_status_redraw()) redraw |= R_STATUS;   /* tags, power, USB, minute */
        if (ev == IDLE_POWERED) redraw = R_ALL;
        if (ev != IDLE_NONE) continue;

        if (d != 0xFF && n < PIN_MAX) {
            out[n++] = (char)d;
            redraw |= R_FIELD;
        } else if (key == sk_Del && n) {
            n--;
            redraw |= R_FIELD;
        } else if (key == sk_Clear) {
            if (!n) return 0;
            n = 0;
            redraw |= R_FIELD;
        } else if (key == sk_Enter) {
            if (n >= PIN_MIN) return n;
            hint = "Passcode is too short!";
            hint_err = true;
            redraw |= R_MSG;
        }

        if (redraw & R_ALL) {
            begin_frame();
            draw_status_bar();
            draw_padlock(GFX_LCD_WIDTH / 2, 62, C_ACCENT, 0);
            gfx_SetTextScale(2, 2);
            text_color(C_WHITE);
            print_centered(title, 110);
            gfx_SetTextScale(1, 1);
            text_color(C_SOFT);
            print_centered("[DEL] erase   [CLEAR] cancel", 222);
            redraw |= R_FIELD | R_MSG;
        } else if (redraw & R_STATUS) {
            draw_status_bar();
        }
        if (redraw & R_FIELD) {
            draw_field(n, 144, 0, C_WHITE);     /* opaque box: no background needed */
        }
        if (redraw & R_MSG) {
            draw_bg_band(182, 14);
            text_color(hint_err ? C_ERROR : C_SOFT);
            print_centered(hint, 185);
        }
        if (redraw & R_ALL) end_frame();
        redraw = 0;
    }
}

static void flash_message(const char *msg, uint8_t color)
{
    begin_frame();
    draw_status_bar();
    draw_padlock(GFX_LCD_WIDTH / 2, 62, color, 0);
    gfx_SetTextScale(2, 2);
    text_color(color);
    print_centered(msg, 120);
    gfx_SetTextScale(1, 1);
    end_frame();
    msleep(1100);
    while (os_GetCSC());
}

/* Set a new passcode (with confirmation). Returns true on success. */
static bool setup_pin(void)
{
    char a[PIN_MAX], b[PIN_MAX];

    for (;;) {
        uint8_t la = prompt_new_pin("New Passcode", a);
        if (!la) return false;
        uint8_t lb = prompt_new_pin("Confirm Passcode", b);
        if (!lb) {
            lock_wipe(a, sizeof a);
            return false;
        }
        if (la == lb && !memcmp(a, b, la)) {
            cfg.magic = SETTINGS_MAGIC;
            cfg.pin_len = la;
            cfg.salt = (unsigned int)rtc_Time() ^ ((unsigned int)rand() << 4);
            cfg.hash = hash_pin(a, la, cfg.salt);
            lock_wipe(a, sizeof a);
            lock_wipe(b, sizeof b);
            save_settings();
            flash_message("Passcode Saved", C_OK);
            return true;
        }
        lock_wipe(a, sizeof a);
        lock_wipe(b, sizeof b);
        flash_message("Didn't Match", C_ERROR);
    }
}

/* ---- lock screen ------------------------------------------------------- */

/* Lock screen layout: each piece repaints its own strip of background. */
/*
 * Clock rows 30-77. Bottom-anchored stack, ending a few pixels above the key
 * hints (rows 211-232, two lines): padlock 120-155 (raised shackle from 111), prompt line
 * 165-172 (shows "Enter Passcode", or the wrong-passcode / lockout message in
 * its place), box 179-206. The name fills the gap between clock and padlock.
 */
#define LOCK_PAD_Y    132     /* padlock body top (shackle centre) */
#define LOCK_PROMPT_Y 165
#define LOCK_FIELD_Y  179
#define NAME_TOP      80      /* first row below the clock */
#define NAME_BOTTOM   110     /* last row above the raised shackle */

/*
 * Name, centred in the gap between the clock and the padlock: the largest
 * whole scale that fits the width (up to 4x), then 25% smaller (x 3/4),
 * except at 1x.
 */
static void draw_name(void)
{
    if (!cfg.name[0]) return;
    int h;
    if (std_font_ready()) {
        static const uint8_t heights[] = { 24, 18, 12, 8 };
        h = fit_height(cfg.name, heights, sizeof heights);
    } else {
        uint8_t scale = 4;
        while (scale > 1 && strlen(cfg.name) * 8 * scale > GFX_LCD_WIDTH - 8) scale--;
        /* at 1x the 8 px font can't lose rows and stay readable: keep it as is */
        h = scale > 1 ? 6 * scale : 8;
    }
    text_draw_centered(cfg.name, NAME_TOP + (NAME_BOTTOM - NAME_TOP + 1 - h) / 2, h, C_WHITE);
}

static void lock_clock(void)
{
    draw_bg_band(26, 54);           /* rows 26-79: stops above the name */
    draw_clock(30);
}

static void lock_padlock(uint8_t color, uint8_t lift)
{
    /* from the fully raised shackle's top to the bottom of the body */
    draw_bg_band(LOCK_PAD_Y - 21, 46);
    draw_padlock(GFX_LCD_WIDTH / 2, LOCK_PAD_Y, color, lift);
}

/* The box is opaque, so it only needs the background behind it when it moves. */
static void lock_field(uint8_t typed, int shake, uint8_t color, bool moved)
{
    if (moved) draw_bg_band(LOCK_FIELD_Y - 2, 32);
    draw_field(typed, LOCK_FIELD_Y, shake, color);
}

/* Prompt line: "Enter Passcode", or a message (wrong passcode etc.) instead. */
static void draw_prompt(const char *msg, uint8_t color)
{
    text_color(msg ? color : C_WHITE);
    print_centered(msg ? msg : "Enter Passcode", LOCK_PROMPT_Y);
}

static void lock_msg(const char *msg, uint8_t color)
{
    draw_bg_band(LOCK_PROMPT_Y - 3, 14);
    draw_prompt(msg, color);
}

static void render_lock_full(uint8_t typed, const char *msg)
{
    begin_frame();
    draw_status_bar();
    draw_clock(30);
    draw_name();
    draw_padlock(GFX_LCD_WIDTH / 2, LOCK_PAD_Y, C_ACCENT, 0);
    draw_prompt(msg, C_ERROR);
    draw_field(typed, LOCK_FIELD_Y, 0, C_WHITE);
    text_color(C_SOFT);
    print_centered("[ON] always-on   [2nd][ON] turn off", 211);
    print_centered("[ALPHA][ON] USB power bank", 225);
    end_frame();
}

static void unlock_animation(uint8_t typed)
{
    lock_field(typed, 0, C_OK, false);
    lock_msg("Unlocked", C_OK);
    for (uint8_t lift = 0; lift <= 9; lift += 3) {
        lock_padlock(C_OK, lift);
        msleep(30);
    }
    msleep(300);
}

static void shake_animation(uint8_t typed)
{
    static const int8_t offs[] = { -10, 10, -8, 8, -5, 5, -2, 2, 0 };
    for (uint8_t i = 0; i < sizeof offs; i++) {
        lock_field(typed, offs[i], C_ERROR, true);
        msleep(25);
    }
}

static unsigned int lockout_seconds(uint8_t fails)
{
    uint8_t level = fails / FAILS_PER_LOCK;   /* 1, 2, 3 ... */
    if (level == 0) return 0;
    if (level > 5) level = 5;
    return 30u << (level - 1);                /* 30s, 60s, 2m, 4m, 8m */
}

/*
 * Wrong-guess counter. Kept in RAM only: the program cannot be left while
 * locked, and writing to flash on every guess would wear it out.
 */
static uint8_t fails;

static void lock_screen(void)
{
    on_lock_screen = true;
    char entry[PIN_MAX];
    uint8_t n = 0;
    uint8_t redraw = R_ALL;
    unsigned int lock_until = 0;
    uint8_t shown_sec = rtc_Seconds;
    uint8_t shown_min = rtc_Minutes;
    char msg[32];
    const char *msg_ptr = NULL;

    for (;;) {
        uint8_t key = os_GetCSC();
        bool submit = false;

        bool was_aod = aod_active;
        uint8_t ev = idle_update(key);
        if (take_status_redraw()) redraw |= R_STATUS;   /* tags, power, USB, minute */
        if (was_aod && !aod_active) redraw = R_ALL;    /* left the clock face */

        if (ev == IDLE_POWERED) {
            /* just turned back on: start from a fresh screen */
            n = 0;
            lock_wipe(entry, sizeof entry);
            if (!lock_until) msg_ptr = NULL;
            redraw = R_ALL;
            continue;
        }
        if (ev == IDLE_WOKE) continue;
        if (ev == IDLE_ON) {
            if (aod_active) {
                undim();                    /* [ON] again: back to the lock screen */
                redraw = R_ALL;
            } else {
                aod_requested = true;       /* show the clock face (below) */
            }
            continue;
        }

        if (key) {
            uint8_t d = pin_symbol(key);
            if (uptime < lock_until) {
                /* ignore input during a lockout */
            } else if (d != 0xFF && n < PIN_MAX) {
                /* no auto-submit: that would reveal the passcode length */
                entry[n++] = (char)d;
                if (msg_ptr) redraw |= R_MSG;
                msg_ptr = NULL;
                redraw |= R_FIELD;
            } else if (key == sk_Del && n) {
                n--;
                redraw |= R_FIELD;
            } else if (key == sk_Clear) {
                n = 0;
                if (msg_ptr) redraw |= R_MSG;
                msg_ptr = NULL;
                redraw |= R_FIELD;
            } else if (key == sk_Enter && n) {
                submit = true;
            }
        }

        if (submit) {
            lock_field(n, 0, C_WHITE, false);
            bool ok = n == cfg.pin_len &&
                      hash_pin(entry, n, cfg.salt) == cfg.hash;
            lock_wipe(entry, sizeof entry);
            if (ok) {
                fails = 0;
                unlock_animation(n);
                on_lock_screen = false;
                return;
            }
            if (fails < 250) fails++;
            shake_animation(n);
            n = 0;
            if (fails % FAILS_PER_LOCK == 0) {
                lock_until = uptime + lockout_seconds(fails);
            } else {
                char *p = msg;
                strcpy(p, "Wrong passcode (");
                p += strlen(p);
                p = put_uint(p, fails % FAILS_PER_LOCK);
                *p++ = '/';
                p = put_uint(p, FAILS_PER_LOCK);
                *p++ = ')';
                *p = '\0';
                msg_ptr = msg;
            }
            redraw |= R_FIELD | R_MSG;
        }

        if (uptime < lock_until) {
            char *p = msg;
            strcpy(p, "Too many tries. Wait ");
            p += strlen(p);
            p = put_uint(p, lock_until - uptime);
            *p++ = 's';
            *p = '\0';
            msg_ptr = msg;
        } else if (lock_until) {
            /* lockout just ended */
            lock_until = 0;
            msg_ptr = NULL;
            redraw |= R_MSG;
        }

        if (rtc_Seconds != shown_sec) {
            shown_sec = rtc_Seconds;
            if (lock_until) redraw |= R_MSG;    /* countdown */
        }
        if (rtc_Minutes != shown_min) {
            shown_min = rtc_Minutes;
            redraw |= R_CLOCK | R_STATUS;       /* time, date, battery */
        }

        /*
         * Switch to the low-power clock face: when dimmed with always-on
         * enabled, or on request ([ON]) whatever the setting. One opened
         * with [ON] stays up until a key is pressed (no auto-off).
         */
        if (!aod_active && (aod_requested || (dimmed && cfg.always_on))) {
            aod_manual = aod_requested;
            aod_requested = false;
            n = 0;
            lock_wipe(entry, sizeof entry);
            dimmed = true;                  /* aod_enter sets the brightness */
            aod_enter();
        }
        if (aod_active) {
            /* new minute, or the charger was plugged in / pulled out */
            if (redraw & (R_CLOCK | R_STATUS)) aod_show();
            redraw = 0;                         /* the clock face is showing */
            /* nothing to do until a key, [ON] or the next minute; the USB
               host driver needs polling, so stay awake while it runs */
            if (!usb_host_on) aod_sleep();
            continue;
        }

        if (redraw & R_ALL) {
            render_lock_full(n, msg_ptr);
        } else if (redraw) {
            /*
             * Status bar and clock: drawn in the hidden buffer, then copied
             * to the screen in one go, so a new minute appears at once
             * instead of visibly building down the screen.
             */
            if (redraw & (R_STATUS | R_CLOCK)) {
                gfx_SetDrawBuffer();
                if (redraw & R_STATUS) draw_status_bar();
                if (redraw & R_CLOCK) lock_clock();
                gfx_SetDrawScreen();
                if (redraw & R_STATUS) gfx_BlitLines(gfx_buffer, 0, 22);
                if (redraw & R_CLOCK) gfx_BlitLines(gfx_buffer, 26, 54);
            }
            if (redraw & R_FIELD) lock_field(n, 0, C_WHITE, false);
            if (redraw & R_MSG) lock_msg(msg_ptr, C_ERROR);
        }
        redraw = 0;
    }
}

/* ---- settings menu (shown after unlocking) ----------------------------- */

enum { M_EXIT, M_LOCK, M_PIN, M_NAME,
#if !LOCK_LITE
       M_FONT,
#endif
       M_THEME, M_CLOCK, M_AOD, M_REMOVE, M_COUNT };

/* "< value >" for a row that can be changed with the arrow keys */
static const char *arrows(char *buf, const char *value)
{
    strcpy(buf, "< ");
    strcat(buf, value);
    strcat(buf, " >");
    return buf;
}

/*
 * Draw a list panel: labels on the left, optional values on the right, the
 * selected row highlighted, red_row (if any) in red. The panel is opaque, so
 * redrawing it needs no background.
 */
static void draw_list(const char *const *labels, const char *const *values,
                      uint8_t count, uint8_t sel, int py, int rowh, int8_t red_row)
{
    const int px = 32, pw = 256;
    gfx_SetColor(C_PANEL);
    gfx_FillRectangle_NoClip(px, py, pw, rowh * count + 8);
    gfx_SetColor(C_ACCENT);
    gfx_Rectangle_NoClip(px, py, pw, rowh * count + 8);

    for (uint8_t i = 0; i < count; i++) {
        int y = py + 4 + i * rowh;
        int ty = y + (rowh - 7) / 2;
        if (i == sel) {
            gfx_SetColor(C_SELECT);
            gfx_FillRectangle_NoClip(px + 4, y, pw - 8, rowh);
        }
        text_color(i == sel ? C_DARK : (i == red_row ? C_ERROR : C_WHITE));
        gfx_PrintStringXY(labels[i], px + 14, ty);
        if (values[i]) {
            gfx_PrintStringXY(values[i], px + pw - 14 - (int)gfx_GetStringWidth(values[i]), ty);
        }
    }
}

static void draw_menu(const char *const labels[M_COUNT], uint8_t sel)
{
    char theme[16];
    const char *values[M_COUNT] = { 0 };
#if !LOCK_LITE
    char font[16];
    values[M_FONT]  = arrows(font, font_names[cfg.font]);
#endif
    values[M_THEME] = arrows(theme, themes[cfg.theme].name);
    values[M_CLOCK] = cfg.clock24 ? "< 24-hour >" : "< 12-hour >";
    values[M_AOD]   = cfg.always_on ? "On >" : "Off >";   /* [ENTER] opens its settings */
    values[M_NAME]  = cfg.name[0] ? cfg.name : "(none) >";
    draw_list(labels, values, M_COUNT, sel, 54, M_COUNT > 8 ? 17 : 19, M_REMOVE);
}

/* ---- always-on display settings ---------------------------------------- */

enum { A_ENABLED, A_SIZE, A_BG, A_POS, A_BRIGHT, A_NAME, A_DATE, A_BATT,
       A_LOCKED, A_PREVIEW, A_BACK, A_COUNT };

static void draw_aod_menu(uint8_t sel)
{
    static const char *const labels[A_COUNT] = {
        "Enabled", "Clock Size", "Background", "Position", "Brightness",
        "Show Name", "Show Date", "Show Battery", "Show \"Locked\"", "Preview", "Back"
    };
    char b1[16], b3[16], b4[16], b5[16];
    const char *values[A_COUNT] = { 0 };
    values[A_ENABLED] = cfg.always_on ? "< On >" : "< Off >";
    values[A_SIZE]    = arrows(b1, aod_size_names[cfg.aod_size]);
    values[A_BG]      = arrows(b5, aod_bgs[cfg.aod_bg].name);
    values[A_POS]     = arrows(b3, aod_pos_names[cfg.aod_pos]);
    values[A_BRIGHT]  = arrows(b4, aod_bright_names[cfg.aod_bright]);
    values[A_NAME]    = !cfg.name[0] ? "(no name)" :
                        cfg.aod_show & AOD_HIDE_NAME ? "< Off >" : "< On >";
    values[A_DATE]    = cfg.aod_show & AOD_SHOW_DATE ? "< On >" : "< Off >";
    values[A_BATT]    = cfg.aod_show & AOD_SHOW_BATTERY ? "< On >" : "< Off >";
    values[A_LOCKED]  = cfg.aod_show & AOD_SHOW_LOCKED ? "< On >" : "< Off >";
    values[A_PREVIEW] = "[ENTER]";
    draw_list(labels, values, A_COUNT, sel, 42, 16, -1);
}

static uint8_t cycle(uint8_t v, uint8_t count, bool back)
{
    return back ? (v ? v - 1 : count - 1) : (uint8_t)((v + 1) % count);
}

/* Show the real always-on screen until a key is pressed. */
static void aod_preview(void)
{
    while (os_GetCSC()) ;
    aod_enter();
    while (!os_GetCSC()) {
        if (usb_host_on) usb_HandleEvents();
    }
    undim();                        /* leaves the clock face, restores brightness */
    tick();
    last_input = uptime;
}

/* Returns true if the menu should lock (turned off, or idle too long). */
static bool aod_settings_menu(bool *changed)
{
    uint8_t sel = 0;
    uint8_t redraw = R_ALL;

    for (;;) {
        uint8_t key = os_GetCSC();

        uint8_t ev = idle_update(key);
        if (take_status_redraw()) redraw |= R_STATUS;   /* tags, power, USB, minute */
        if (ev == IDLE_ON) aod_requested = true;
        if (ev == IDLE_POWERED || ev == IDLE_ON) return true;
        if (ev == IDLE_WOKE) continue;
        if (cfg.always_on && uptime - last_input >= OFF_SECONDS) return true;

        bool left = key == sk_Left;
        if (key == sk_Up) {
            sel = cycle(sel, A_COUNT, true);
            redraw |= R_MENU;
        } else if (key == sk_Down) {
            sel = cycle(sel, A_COUNT, false);
            redraw |= R_MENU;
        } else if (key == sk_Clear || (key == sk_Enter && sel == A_BACK)) {
            return false;
        } else if (key == sk_Enter && sel == A_PREVIEW) {
            aod_preview();
            redraw = R_ALL;
        } else if (key == sk_Left || key == sk_Right || key == sk_Enter) {
            switch (sel) {
                case A_ENABLED: cfg.always_on = !cfg.always_on; break;
                case A_SIZE:    cfg.aod_size = cycle(cfg.aod_size, NUM_AOD_SIZES, left); break;
                case A_BG:      cfg.aod_bg = cycle(cfg.aod_bg, NUM_AOD_BGS, left); break;
                case A_POS:     cfg.aod_pos = cycle(cfg.aod_pos, 3, left); break;
                case A_BRIGHT:  cfg.aod_bright = cycle(cfg.aod_bright, 3, left); break;
                case A_NAME:    cfg.aod_show ^= AOD_HIDE_NAME; break;
                case A_DATE:    cfg.aod_show ^= AOD_SHOW_DATE; break;
                case A_BATT:    cfg.aod_show ^= AOD_SHOW_BATTERY; break;
                case A_LOCKED:  cfg.aod_show ^= AOD_SHOW_LOCKED; break;
                default: break;
            }
            *changed = true;
            redraw |= R_MENU;
        }

        if (redraw & R_ALL) {
            begin_frame();
            draw_status_bar();
            gfx_SetTextScale(2, 2);
            text_color(C_WHITE);
            print_centered("Always-On Display", 24);
            gfx_SetTextScale(1, 1);
            text_color(C_SOFT);
            print_centered("[ARROWS] move/change  [CLEAR] back", 228);
            draw_aod_menu(sel);
            end_frame();
        } else {
            if (redraw & R_STATUS) draw_status_bar();
            if (redraw & R_MENU) draw_aod_menu(sel);
        }
        redraw = 0;
    }
}

/* ---- name editor -------------------------------------------------------- */

enum { MODE_UPPER, MODE_LOWER, MODE_DIGITS, MODE_COUNT };

/* The calculator's ALPHA letters, plus a few punctuation keys. */
static const struct { uint8_t key; char c; } alpha_keys[] = {
    { sk_Math, 'A' }, { sk_Apps, 'B' }, { sk_Prgm, 'C' }, { sk_Recip, 'D' },
    { sk_Sin, 'E' }, { sk_Cos, 'F' }, { sk_Tan, 'G' }, { sk_Power, 'H' },
    { sk_Square, 'I' }, { sk_Comma, 'J' }, { sk_LParen, 'K' }, { sk_RParen, 'L' },
    { sk_Div, 'M' }, { sk_Log, 'N' }, { sk_7, 'O' }, { sk_8, 'P' },
    { sk_9, 'Q' }, { sk_Mul, 'R' }, { sk_Ln, 'S' }, { sk_4, 'T' },
    { sk_5, 'U' }, { sk_6, 'V' }, { sk_Sub, 'W' }, { sk_Store, 'X' },
    { sk_1, 'Y' }, { sk_2, 'Z' }, { sk_0, ' ' }, { sk_DecPnt, '.' },
    { sk_Chs, '?' }, { sk_Add, '\'' }, { sk_3, '!' },
};

static char key_char(uint8_t key, uint8_t mode)
{
    if (mode == MODE_DIGITS) {
        uint8_t d = key_to_digit(key);
        if (d != 0xFF) return (char)('0' + d);
        if (key == sk_DecPnt) return '.';
        if (key == sk_Sub || key == sk_Chs) return '-';
        if (key == sk_Add) return '+';
        return 0;
    }
    for (uint8_t i = 0; i < sizeof alpha_keys / sizeof alpha_keys[0]; i++) {
        if (alpha_keys[i].key == key) {
            char c = alpha_keys[i].c;
            if (mode == MODE_LOWER && c >= 'A' && c <= 'Z') c += 'a' - 'A';
            return c;
        }
    }
    return 0;
}

static void draw_name_box(const char *text, uint8_t mode)
{
    static const char *const mode_names[MODE_COUNT] = { "ABC", "abc", "123" };
    const int x = 32, y = 90, w = 256, h = 28;

    gfx_SetColor(C_PANEL);
    gfx_FillRectangle_NoClip(x, y, w, h);
    gfx_SetColor(C_ACCENT);
    gfx_Rectangle_NoClip(x, y, w, h);
    gfx_Rectangle_NoClip(x + 1, y + 1, w - 2, h - 2);
    text_color(C_WHITE);
    gfx_PrintStringXY(text, x + 10, y + 10);
    if (strlen(text) < NAME_MAX) {
        text_color(C_ACCENT);
        gfx_PrintString("_");               /* cursor */
    }
    /* typing mode tag at the right end of the box */
    gfx_SetColor(C_ACCENT);
    gfx_FillRectangle_NoClip(x + w - 36, y + 7, 30, 14);
    text_color(C_DARK);
    gfx_PrintStringXY(mode_names[mode], x + w - 33, y + 10);
}

/*
 * Edit the lock screen name. [ENTER] saves, [CLEAR] cancels (or clears the
 * text first if there is any). Returns true if the menu should lock.
 */
static bool name_editor(bool *changed)
{
    char text[NAME_MAX + 1];
    uint8_t len = (uint8_t)strlen(cfg.name);
    uint8_t mode = MODE_UPPER;
    uint8_t redraw = R_ALL;

    strcpy(text, cfg.name);
    for (;;) {
        uint8_t key = os_GetCSC();

        uint8_t ev = idle_update(key);
        if (take_status_redraw()) redraw |= R_STATUS;   /* tags, power, USB, minute */
        if (ev == IDLE_ON) aod_requested = true;
        if (ev == IDLE_POWERED || ev == IDLE_ON) return true;
        if (ev == IDLE_WOKE) continue;
        if (cfg.always_on && uptime - last_input >= OFF_SECONDS) return true;

        char c = key_char(key, mode);
        if (c && len < NAME_MAX) {
            text[len++] = c;
            text[len] = '\0';
            redraw |= R_FIELD;
        } else if (key == sk_Alpha) {
            mode = (uint8_t)((mode + 1) % MODE_COUNT);
            redraw |= R_FIELD;
        } else if (key == sk_Del && len) {
            text[--len] = '\0';
            redraw |= R_FIELD;
        } else if (key == sk_Clear) {
            if (!len) return false;         /* cancel */
            len = 0;
            text[0] = '\0';
            redraw |= R_FIELD;
        } else if (key == sk_Enter) {
            /* trim trailing spaces */
            while (len && text[len - 1] == ' ') text[--len] = '\0';
            if (strcmp(text, cfg.name)) {
                strcpy(cfg.name, text);
                *changed = true;
            }
            return false;
        }

        if (redraw & R_ALL) {
            begin_frame();
            draw_status_bar();
            gfx_SetTextScale(2, 2);
            text_color(C_WHITE);
            print_centered("Lock Screen Name", 44);
            gfx_SetTextScale(1, 1);
            text_color(C_SOFT);
            print_centered("Shown under the clock (empty = none)", 130);
            print_centered("[ALPHA] ABC/abc/123   [0] space", 178);
            print_centered("[DEL] erase   [CLEAR] clear/cancel", 194);
            print_centered("[ENTER] save", 210);
            draw_name_box(text, mode);
            end_frame();
        } else {
            if (redraw & R_STATUS) draw_status_bar();
            if (redraw & R_FIELD) draw_name_box(text, mode);   /* opaque box */
        }
        redraw = 0;
    }
}

/* ---- confirm dialog ---------------------------------------------------- */

enum { CONFIRM_NO, CONFIRM_YES, CONFIRM_LOCK };

static void draw_confirm(const char *title, const char *line1, const char *line2,
                         bool yes_selected)
{
    const int x = 24, y = 70, w = 272, h = 104;
    gfx_SetColor(C_PANEL);
    gfx_FillRectangle_NoClip(x, y, w, h);
    gfx_SetColor(C_ERROR);
    gfx_Rectangle_NoClip(x, y, w, h);
    gfx_Rectangle_NoClip(x + 1, y + 1, w - 2, h - 2);

    gfx_SetTextScale(2, 2);
    text_color(C_ERROR);
    print_centered(title, y + 12);
    gfx_SetTextScale(1, 1);
    text_color(C_WHITE);
    print_centered(line1, y + 38);
    print_centered(line2, y + 50);

    /* [ No ]  [ Yes ] buttons; the selected one is filled */
    static const char *const labels[2] = { "No", "Yes" };
    for (uint8_t i = 0; i < 2; i++) {
        int bx = x + 52 + i * 96, by = y + 70, bw = 72, bh = 22;
        bool sel = (i == 1) == yes_selected;
        gfx_SetColor(sel ? (i ? C_ERROR : C_SELECT) : C_PANEL);
        gfx_FillRectangle_NoClip(bx, by, bw, bh);
        gfx_SetColor(i ? C_ERROR : C_ACCENT);
        gfx_Rectangle_NoClip(bx, by, bw, bh);
        text_color(sel ? C_DARK : C_WHITE);
        gfx_PrintStringXY(labels[i], bx + (bw - (int)gfx_GetStringWidth(labels[i])) / 2, by + 7);
    }
}

/*
 * Ask a yes/no question over the current screen. Defaults to No. [LEFT] /
 * [RIGHT] choose, [ENTER] answers, [CLEAR] is No. Returns CONFIRM_LOCK if
 * the calculator was turned off, [ON] was pressed or it sat idle too long.
 */
static uint8_t confirm(const char *title, const char *line1, const char *line2)
{
    bool yes = false;
    bool redraw = true;

    while (os_GetCSC()) ;
    for (;;) {
        uint8_t key = os_GetCSC();
        uint8_t ev = idle_update(key);
        if (ev == IDLE_ON) aod_requested = true;
        if (ev == IDLE_POWERED || ev == IDLE_ON) return CONFIRM_LOCK;
        if (ev == IDLE_WOKE) continue;
        if (cfg.always_on && uptime - last_input >= OFF_SECONDS) return CONFIRM_LOCK;

        if (key == sk_Left || key == sk_Right) {
            yes = !yes;
            redraw = true;
        } else if (key == sk_Enter) {
            return yes ? CONFIRM_YES : CONFIRM_NO;
        } else if (key == sk_Clear) {
            return CONFIRM_NO;
        }
        if (redraw) {
            redraw = false;
            draw_confirm(title, line1, line2, yes);   /* opaque box */
        }
    }
}

/* returns true to lock again, false to exit */
static bool settings_menu(void)
{
    static const char *const labels[M_COUNT] = {
        "Exit to OS", "Lock Now", "Change Passcode", "Name",
#if !LOCK_LITE
        "Font",
#endif
        "Theme", "Clock", "Always-On Display", "Remove Passcode"
    };
    uint8_t sel = 0;
    uint8_t redraw = R_ALL;
    bool changed = false;

    for (;;) {
        uint8_t key = os_GetCSC();

        uint8_t ev = idle_update(key);
        if (take_status_redraw()) redraw |= R_STATUS;   /* tags, power, USB, minute */
        if (ev == IDLE_POWERED || ev == IDLE_ON) {
            if (changed) save_settings();
            if (ev == IDLE_ON) aod_requested = true;
            return true;            /* lock (on the clock face for [ON]) */
        }
        if (ev == IDLE_WOKE) continue;
        if (cfg.always_on && uptime - last_input >= OFF_SECONDS) {
            /* always-on never turns off, so lock instead of staying unlocked */
            if (changed) save_settings();
            return true;
        }

        switch (key) {
            case sk_Up:
                sel = sel ? sel - 1 : M_COUNT - 1;
                redraw |= R_MENU;
                break;
            case sk_Down:
                sel = (uint8_t)((sel + 1) % M_COUNT);
                redraw |= R_MENU;
                break;
            case sk_Left:
            case sk_Right:
            case sk_Enter:
                if (sel == M_THEME) {
                    if (key == sk_Left)
                        cfg.theme = cfg.theme ? cfg.theme - 1 : NUM_THEMES - 1;
                    else
                        cfg.theme = (uint8_t)((cfg.theme + 1) % NUM_THEMES);
                    apply_theme();      /* palette swap recolors instantly */
                    changed = true;
                    redraw |= R_MENU;
#if !LOCK_LITE
                } else if (sel == M_FONT) {
                    cfg.font = cycle(cfg.font, NUM_FONTS, key == sk_Left);
                    changed = true;
                    redraw |= R_MENU;
#endif
                } else if (sel == M_CLOCK) {
                    cfg.clock24 = !cfg.clock24;
                    changed = true;
                    redraw |= R_MENU;

                } else if (sel == M_AOD && key != sk_Enter) {
                    cfg.always_on = !cfg.always_on;
                    changed = true;
                    redraw |= R_MENU;
                } else if (sel == M_AOD) {
                    if (aod_settings_menu(&changed)) {
                        if (changed) save_settings();
                        return true;        /* turned off or idle: lock */
                    }
                    redraw = R_ALL;
                } else if (key == sk_Enter) {
                    if (changed) save_settings();
                    switch (sel) {
                        case M_EXIT:
                            return false;
                        case M_LOCK:
                            return true;
                        case M_PIN:
                            setup_pin();
                            redraw = R_ALL;
                            break;
                        case M_NAME:
                            if (name_editor(&changed)) {
                                if (changed) save_settings();
                                return true;    /* turned off or idle: lock */
                            }
                            if (changed) save_settings();
                            redraw = R_ALL;
                            break;
                        case M_REMOVE: {
                            uint8_t answer = confirm("Remove Passcode?",
                                                     "The lock and all settings",
                                                     "will be deleted.");
                            if (answer == CONFIRM_LOCK) return true;
                            if (answer == CONFIRM_NO) {
                                redraw = R_ALL;     /* back to the menu */
                                break;
                            }
                            ti_Delete(APPVAR_NAME);
                            flash_message("Passcode Removed", C_OK);
                            cfg.pin_len = 0;
                            return false;
                        }
                    }
                    changed = false;
                }
                break;
            case sk_Clear:
                if (changed) save_settings();
                return false;
            default:
                break;
        }

        if (redraw & R_ALL) {
            begin_frame();
            draw_status_bar();
            gfx_SetTextScale(2, 2);
            text_color(C_WHITE);
            print_centered("Settings", 32);
            gfx_SetTextScale(1, 1);
            text_color(C_SOFT);
            print_centered("[ARROWS] move/change  [ENTER] select", 222);
            draw_menu(labels, sel);
            end_frame();
        } else {
            if (redraw & R_STATUS) draw_status_bar();
            if (redraw & R_MENU) draw_menu(labels, sel);  /* opaque panel */
        }
        redraw = 0;
    }
}

/* ---- entry point ------------------------------------------------------- */

int main(void)
{
    saved_backlight = lcd_BacklightLevel;
    kb_DisableOnLatch();            /* kb_On = live state of the ON key */
    srand((unsigned int)rtc_Time());

    bool have_pin = load_settings();
    if (!have_pin) {
        memset(&cfg, 0, sizeof cfg);
        aod_defaults();
    }

#if !LOCK_LITE
    std_font_capture();             /* needs the OS's 16 bpp screen: before gfx_Begin */
#endif
    gfx_Begin();
    gfx_SetDrawBuffer();
    gfx_SetTextTransparentColor(C_TRANSP);
    gfx_SetTextBGColor(C_TRANSP);
    apply_theme();

    if (have_pin) {
        lock_screen();
    } else if (!setup_pin()) {
        goto done;          /* first-run setup cancelled */
    }
    /* settings menu; "Lock Now" returns true and locks again */
    while (settings_menu()) {
        lock_screen();
    }

done:

    if (usb_host_on) usb_host_stop();   /* required before exiting */
    undim();
    if (aod_closing) aod_restore_lcd();
    gfx_End();
    return 0;
}
