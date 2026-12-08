/*
 * LOCK - a color lock screen for the TI-84 Plus CE
 *
 * Run the program to lock the calculator; [2nd][ON] turns the calculator off
 * and it wakes back into the lock screen. The passcode (4-16 digits) is set
 * on first launch and stored salted + hashed in the archived appvar LockScr.
 * After unlocking, a settings menu lets you change the passcode, theme and
 * clock format.
 */

#include <graphx.h>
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

/* ---- assembly routines (lowlevel.asm) ------------------------------------- */
unsigned int lock_hash(const void *data, uint8_t len, unsigned int seed);
void lock_wipe(void *data, uint8_t len);
void lock_power_off(void);
void lock_pack_1bpp(uint8_t *buf);

/* ---- configuration ----------------------------------------------------- */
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
#define NUM_COLORS  72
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
} settings_t;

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

/* Seconds counter driven by the RTC, so it works without timers. */
static uint8_t last_rtc_sec = 0xFF;
static unsigned int uptime;

static void tick(void)
{
    uint8_t s = rtc_Seconds;
    if (s != last_rtc_sec) {
        if (last_rtc_sec != 0xFF) uptime++;
        last_rtc_sec = s;
    }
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

static void end_frame(void)
{
    gfx_BlitBuffer();               /* copy the finished frame to the screen */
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
 * Battery level and charging state. Both are cheap reads, so they're read
 * fresh every time the battery is drawn.
 *
 * The level comes from the OS's saved reading, os_BatteryStatus, and not
 * from boot_GetBatteryStatus: measuring the voltage reconfigures the power
 * and GPIO ports (00h, 07h, 09h, 0Ah), which the OS's background charger code
 * puts back. That code doesn't run while a program is open, so after one
 * measurement the "external power" input stopped updating and the charging
 * icon froze. A program can't fix the ports itself: any OUT to them from
 * program code resets the calculator.
 */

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

static void draw_battery(int x, int y)
{
    uint8_t level = os_BatteryStatus;   /* 0..4, kept by the OS */
    bool charging = is_charging(power_bits());
    if (level > 4) level = 4;
    uint8_t fill = level <= 1 ? C_ERROR : C_WHITE;

    gfx_SetColor(C_WHITE);
    gfx_Rectangle_NoClip(x, y, 22, 11);
    gfx_FillRectangle_NoClip(x + 22, y + 3, 2, 5);
    if (level) {
        gfx_SetColor(fill);
        gfx_FillRectangle_NoClip(x + 2, y + 2, level * 18 / 4, 7);
    }
    if (charging) {
        text_color(C_OK);
        gfx_PrintStringXY("+", x - 10, y + 2);
    }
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

static void draw_status_bar(void)
{
    char buf[32];

    format_date(buf);
    draw_bg_band(0, 22);
    gfx_SetTextScale(1, 1);
    text_color(C_WHITE);
    gfx_PrintStringXY(buf, 8, 8);
    draw_battery(GFX_LCD_WIDTH - 32, 6);
    if (second_armed) {
        gfx_SetColor(C_ACCENT);
        gfx_FillRectangle_NoClip(GFX_LCD_WIDTH - 72, 5, 28, 13);
        text_color(C_DARK);
        gfx_PrintStringXY("2nd", GFX_LCD_WIDTH - 70, 8);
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

/*
 * AM/PM as line drawings with an even stroke (thickness scales with size). graphx's 8x8 font
 * looks lumpy and bold once scaled up, so these three letters are drawn as
 * lines on a 4x6 grid instead. Each glyph is a polyline; 0xFF starts a new stroke.
 */
#define PEN_UP 0xFF
static const uint8_t glyph_A[] = { 0,6, 2,0, 4,6, PEN_UP, 1,4, 3,4 };
static const uint8_t glyph_M[] = { 0,6, 0,0, 2,3, 4,0, 4,6 };
static const uint8_t glyph_P[] = { 0,6, 0,0, 3,0, 4,1, 4,2, 3,3, 0,3 };

/* Stroke thickness grows with the letter height: 13 px -> 2, 16-18 -> 3,
   19 (Huge) -> 4. */
static int ampm_stroke(int h)
{
    int t = h * 4 / 19;
    return t < 1 ? 1 : t;
}

/* Distance from one letter's left edge to the next: 4 grid units + a gap
   of 1.5 units, but never less than the stroke plus 2 px of clear space. */
static int ampm_advance(int h)
{
    int gap = h * 3 / 12;
    if (gap < ampm_stroke(h) + 2) gap = ampm_stroke(h) + 2;
    return h * 8 / 12 + gap;
}

static int ampm_width(int h)
{
    /* two letters, plus the pen's overhang on each side */
    return ampm_advance(h) + h * 8 / 12 + ampm_stroke(h) - 1;
}

/* A line drawn with a square pen t pixels wide (the pen starts at the point). */
static void thick_line(int x0, int y0, int x1, int y1, int t)
{
    for (int oy = 0; oy < t; oy++) {
        for (int ox = 0; ox < t; ox++) {
            gfx_Line(x0 + ox, y0 + oy, x1 + ox, y1 + oy);
        }
    }
}

/*
 * Draw "AM"/"PM" with its top-left at (x, y), h pixels tall (the pen's
 * overhang included).
 */
static void draw_ampm(const char *suffix, int x, int y, int h, uint8_t color)
{
    const int t = ampm_stroke(h);
    h -= t - 1;                             /* the pen's overhang stays inside the box */
    gfx_SetColor(color);
    for (uint8_t i = 0; i < 2; i++) {
        const uint8_t *g;
        uint8_t len;
        if (suffix[i] == 'A')      { g = glyph_A; len = sizeof glyph_A; }
        else if (suffix[i] == 'P') { g = glyph_P; len = sizeof glyph_P; }
        else                       { g = glyph_M; len = sizeof glyph_M; }

        int gx = x + i * ampm_advance(h);
        bool pen = false;
        int px = 0, py = 0;
        for (uint8_t k = 0; k < len; ) {
            if (g[k] == PEN_UP) {
                pen = false;
                k++;
                continue;
            }
            int nx = gx + g[k] * h / 6, ny = y + g[k + 1] * h / 6;
            if (pen) thick_line(px, py, nx, ny, t);
            pen = true;
            px = nx;
            py = ny;
            k += 2;
        }
    }
}

static void draw_clock(int y)
{
    char buf[8];
    const char *suffix;

    format_time(buf, &suffix);

    /* clock centred on the screen; AM/PM to its right, bottom-aligned */
    gfx_SetTextScale(LOCK_CLOCK_SCALE, LOCK_CLOCK_SCALE);
    int w = (int)gfx_GetStringWidth(buf);
    int x = (GFX_LCD_WIDTH - w) / 2;
    text_color(C_WHITE);
    gfx_PrintStringXY(buf, x, y);
    gfx_SetTextScale(1, 1);
    if (suffix) {
        /* the font's glyphs end 1-2 px above the cell bottom: match that */
        draw_ampm(suffix, x + w + 2, y + 8 * LOCK_CLOCK_SCALE - LOCK_SUFFIX_H - 2 * LOCK_CLOCK_SCALE / 2,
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
    for (int dy = -12; dy <= 0; dy++) {
        for (int dx = -12; dx <= 12; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 >= 72 && d2 <= 156) gfx_SetPixel(cx + dx, acy + dy);
        }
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
    if (aod_active) aod_exit();
    lcd_BacklightLevel = saved_backlight;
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

    unsigned int w = gfx_GetStringWidth(str) * num / den;
    unsigned int h = 8u * num / den;
    for (unsigned int r = 0; r < h; r++) {
        const uint8_t *src = text_scratch[r * den / num];
        uint8_t *row = &dest[y + r][x];
        for (unsigned int c = 0; c < w; c++) {
            if (src[c * den / num]) row[c] = color;
        }
    }
}

/* Width of str at scale num/den. */
static unsigned int scaled_width(const char *str, uint8_t num, uint8_t den)
{
    gfx_SetTextScale(1, 1);
    return gfx_GetStringWidth(str) * num / den;
}

static void print_scaled_centered(const char *str, int y, uint8_t num, uint8_t den,
                                  uint8_t color)
{
    int w = (int)scaled_width(str, num, den);
    print_scaled(str, ((int)GFX_LCD_WIDTH - w) / 2, y, num, den, color);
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
static void aod_show(void)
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
    if (show_lock) {
        print_centered("Locked", GFX_LCD_HEIGHT - 18);
    }

    /* name at 3x, stepping down for long names so it fits the width */
    uint8_t name_scale = 3;
    if (show_name) {
        while (name_scale > 1 &&
               strlen(cfg.name) * 8 * name_scale > GFX_LCD_WIDTH - 8) {
            name_scale--;
        }
    }

    /* largest clock size up to the setting that fits the screen width */
    /*
     * AM/PM scales with the clock: 3/8 of its height, drawn thin. The size
     * doesn't depend on the clock mode: it's checked against the widest case,
     * a 5-character time plus AM/PM (the table already fits; this is a guard).
     */
    format_time(buf, &suffix);
    int suffix_h = 3 * half / 2;            /* clock height is 4 * half */
    while (half > 2 && 40 * half / 2 + 4 + ampm_width(3 * half / 2) > GFX_LCD_WIDTH - 8) {
        half--;
        suffix_h = 3 * half / 2;
    }
    int suffix_w = suffix ? 4 + ampm_width(suffix_h) : 0;
    int clock_h = 8 * half / 2;

    int h = clock_h;
    if (show_date) h += 12 + 12;            /* date at 1.5x: 12 px tall */
    if (show_name) h += 12 + 8 * name_scale;
    int y = cfg.aod_pos == 0 ? 28 :
            cfg.aod_pos == 2 ? GFX_LCD_HEIGHT - 30 - h :
            (GFX_LCD_HEIGHT - h) / 2;

    int w = (int)scaled_width(buf, half, 2);
    int x = (GFX_LCD_WIDTH - w - suffix_w) / 2;
    print_scaled(buf, x, y, half, 2, 1);
    if (suffix) {
        draw_ampm(suffix, x + w + 4, y + clock_h - suffix_h - half / 2, suffix_h, 1);
    }
    gfx_SetTextScale(1, 1);
    gfx_SetTextFGColor(1);
    y += clock_h;

    if (show_date) {
        format_date(buf);
        print_scaled_centered(buf, y + 12, 3, 2, 1);     /* 1.5x */
        y += 12 + 12;
    }
    gfx_SetTextFGColor(1);
    if (show_name) {
        gfx_SetTextScale(name_scale, name_scale);
        print_centered(cfg.name, y + 12);
        gfx_SetTextScale(1, 1);
    }

    lock_pack_1bpp(frame);
    lcd_UpBase = (uint24_t)frame;   /* takes effect at the next frame */
}

static void aod_enter(void)
{
    static const uint8_t toward_dark[] = { 1, 2, 5 };   /* out of 3, 3, 6 */
    static const uint8_t out_of[] = { 3, 3, 6 };
    const uint8_t *bg = cfg.aod_bg == 1 ? themes[cfg.theme].top : aod_bgs[cfg.aod_bg].bg;

    aod_saved_control = lcd_Control;
    aod_show();
    lcd_Palette[0] = gfx_RGBTo1555(bg[0], bg[1], bg[2]);     /* background */
    lcd_Palette[1] = gfx_RGBTo1555(255, 255, 255);           /* text: white */
    lcd_Control = (aod_saved_control & ~LCD_BPP_MASK) | LCD_1BPP;
    lcd_BacklightLevel = (uint8_t)(saved_backlight + (255 - saved_backlight) *
                         toward_dark[cfg.aod_bright] / out_of[cfg.aod_bright]);
    boot_Set6MHzModeI();            /* safe now: LCD needs 1/8 the bandwidth */
    aod_active = true;
}

static void aod_exit(void)
{
    boot_Set48MHzModeI();           /* full speed before going back to 8 bpp */
    memset(lcd_Ram, 0, GFX_LCD_WIDTH * GFX_LCD_HEIGHT);  /* blank until redrawn */
    lcd_UpBase = (uint24_t)lcd_Ram;
    lcd_Control = aod_saved_control;
    apply_theme();                  /* palette entries 0 and 1 were changed */
    aod_active = false;
}

/* Turn the calculator "off" until [ON] is pressed (see lowlevel.asm). */
static void power_off(void)
{
    second_armed = false;
    undim();                        /* lock_power_off restores this level */
    lock_power_off();               /* returns when ON is pressed again */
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
        return false;
    }
    if (key) second_armed = false;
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

static uint8_t idle_update(uint8_t key)
{
    tick();
    if (handle_power(key)) return IDLE_POWERED;     /* [2nd][ON] */
    if (on_pressed()) {
        /* [ON] by itself (with [2nd] it was handled just above) */
        last_input = uptime;
        return IDLE_ON;
    }
    if (key) {
        last_input = uptime;
        if (dimmed) {
            undim();
            /* [2nd] still counts, so [2nd][ON] works from a dimmed screen */
            if (key != sk_2nd) return IDLE_WOKE;
        }
        return IDLE_NONE;
    }

    unsigned int idle = uptime - last_input;
    /* no auto-off with always-on, or while a clock face opened by [ON] shows */
    if (idle >= OFF_SECONDS && !cfg.always_on && !(aod_active && aod_manual)) {
        power_off();
        return IDLE_POWERED;
    }
    if (!dimmed && idle >= DIM_SECONDS) dim();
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
    const char *hint = "4-16 digits, then [ENTER]";
    bool hint_err = false;

    for (;;) {
        uint8_t key = os_GetCSC();
        uint8_t d = key_to_digit(key);

        bool prev_armed = second_armed;
        uint8_t ev = idle_update(key);
        /* [2nd] toggles 2nd and any other key clears it: redraw the tag */
        if (second_armed != prev_armed) redraw |= R_STATUS;
        if (power_changed()) redraw |= R_STATUS;   /* charger plugged/unplugged */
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
 * hints (row 211): padlock 120-155 (raised shackle from 111), prompt line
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
    uint8_t scale = 4;
    while (scale > 1 && strlen(cfg.name) * 8 * scale > GFX_LCD_WIDTH - 8) scale--;
    /* at 1x the 8 px font can't lose rows and stay readable: keep it as is */
    uint8_t num = scale > 1 ? 3 * scale : 1, den = scale > 1 ? 4 : 1;
    int h = 8 * num / den;
    print_scaled_centered(cfg.name, NAME_TOP + (NAME_BOTTOM - NAME_TOP + 1 - h) / 2,
                          num, den, C_WHITE);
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
    print_centered("[ENTER] unlock   [DEL] erase", 211);
    print_centered("[2nd][ON] turn off", 225);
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

        bool prev_armed = second_armed;
        bool was_aod = aod_active;
        uint8_t ev = idle_update(key);
        /* [2nd] toggles 2nd and any other key clears it: redraw the tag */
        if (second_armed != prev_armed) redraw |= R_STATUS;
        if (power_changed()) redraw |= R_STATUS;   /* charger plugged/unplugged */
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
            uint8_t d = key_to_digit(key);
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
            if (!dimmed) dim();
            aod_enter();
        }
        if (aod_active) {
            /* new minute, or the charger was plugged in / pulled out */
            if (redraw & (R_CLOCK | R_STATUS)) aod_show();
            redraw = 0;                         /* the clock face is showing */
            continue;
        }

        if (redraw & R_ALL) {
            render_lock_full(n, msg_ptr);
        } else if (redraw) {
            if (redraw & R_STATUS) draw_status_bar();
            if (redraw & R_CLOCK) lock_clock();
            if (redraw & R_FIELD) lock_field(n, 0, C_WHITE, false);
            if (redraw & R_MSG) lock_msg(msg_ptr, C_ERROR);
        }
        redraw = 0;
    }
}

/* ---- settings menu (shown after unlocking) ----------------------------- */

enum { M_EXIT, M_LOCK, M_PIN, M_NAME, M_THEME, M_CLOCK, M_AOD, M_REMOVE, M_COUNT };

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
    values[M_THEME] = arrows(theme, themes[cfg.theme].name);
    values[M_CLOCK] = cfg.clock24 ? "< 24-hour >" : "< 12-hour >";
    values[M_AOD]   = cfg.always_on ? "On >" : "Off >";   /* [ENTER] opens its settings */
    values[M_NAME]  = cfg.name[0] ? cfg.name : "(none) >";
    draw_list(labels, values, M_COUNT, sel, 54, 19, M_REMOVE);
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
    while (!os_GetCSC()) ;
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

        bool prev_armed = second_armed;
        uint8_t ev = idle_update(key);
        if (second_armed != prev_armed) redraw |= R_STATUS;
        if (power_changed()) redraw |= R_STATUS;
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

        bool prev_armed = second_armed;
        uint8_t ev = idle_update(key);
        if (second_armed != prev_armed) redraw |= R_STATUS;
        if (power_changed()) redraw |= R_STATUS;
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

/* returns true to lock again, false to exit */
static bool settings_menu(void)
{
    static const char *const labels[M_COUNT] = {
        "Exit to OS", "Lock Now", "Change Passcode", "Name",
        "Theme", "Clock", "Always-On Display", "Remove Passcode"
    };
    uint8_t sel = 0;
    uint8_t redraw = R_ALL;
    bool changed = false;

    for (;;) {
        uint8_t key = os_GetCSC();

        bool prev_armed = second_armed;
        uint8_t ev = idle_update(key);
        /* [2nd] toggles 2nd and any other key clears it: redraw the tag */
        if (second_armed != prev_armed) redraw |= R_STATUS;
        if (power_changed()) redraw |= R_STATUS;   /* charger plugged/unplugged */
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
                        case M_REMOVE:
                            ti_Delete(APPVAR_NAME);
                            flash_message("Passcode Removed", C_OK);
                            cfg.pin_len = 0;
                            return false;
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

    undim();
    gfx_End();
    return 0;
}
