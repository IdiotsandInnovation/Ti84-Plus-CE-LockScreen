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
} settings_t;

#define AOD_SHOW_DATE     (1 << 0)
#define AOD_SHOW_BATTERY  (1 << 1)
#define AOD_SHOW_LOCKED   (1 << 2)

static const uint8_t aod_sizes[] = { 3, 4, 5, 6 };          /* clock text scale */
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

static void draw_clock(int y)
{
    char buf[8];
    const char *suffix;

    format_time(buf, &suffix);
    gfx_SetTextScale(4, 4);
    text_color(C_WHITE);
    int w = (int)gfx_GetStringWidth(buf);
    int x = (GFX_LCD_WIDTH - w) / 2;
    gfx_PrintStringXY(buf, x, y);
    gfx_SetTextScale(1, 1);
    if (suffix) {
        text_color(C_SOFT);
        gfx_PrintStringXY(suffix, x + w + 4, y + 24);
    }
}

/* Padlock icon. lift > 0 raises the shackle (unlock animation). */
static void draw_padlock(int cx, int cy, uint8_t color, uint8_t lift)
{
    gfx_SetColor(color);
    for (uint8_t r = 9; r <= 12; r++) {
        gfx_Circle(cx, cy - lift, r);
    }
    if (lift) {
        /* draw the shackle legs so it looks pulled out */
        gfx_FillRectangle(cx - 12, cy - lift, 4, lift);
        gfx_FillRectangle(cx + 9, cy - lift, 4, lift / 2);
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
    uint8_t scale = aod_sizes[cfg.aod_size];
    bool show_date = cfg.aod_show & AOD_SHOW_DATE;
    bool show_batt = cfg.aod_show & AOD_SHOW_BATTERY;
    bool show_lock = cfg.aod_show & AOD_SHOW_LOCKED;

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

    int h = 8 * scale;
    if (show_date) h += 12 + 8;
    int y = cfg.aod_pos == 0 ? 28 :
            cfg.aod_pos == 2 ? GFX_LCD_HEIGHT - 30 - h :
            (GFX_LCD_HEIGHT - h) / 2;

    format_time(buf, &suffix);
    gfx_SetTextScale(scale, scale);
    int w = (int)gfx_GetStringWidth(buf);
    int x = (GFX_LCD_WIDTH - w) / 2;
    gfx_PrintStringXY(buf, x, y);
    gfx_SetTextScale(1, 1);
    if (suffix) gfx_PrintStringXY(suffix, x + w + 4, y + 8 * scale - 8);
    y += 8 * scale;

    if (show_date) {
        format_date(buf);
        print_centered(buf, y + 12);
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
};

/*
 * Call once per loop of every screen with the os_GetCSC() result. Handles
 * [2nd][ON], dims after DIM_SECONDS idle and turns off after OFF_SECONDS
 * (unless the always-on display is enabled: then it stays dimmed).
 */
static uint8_t idle_update(uint8_t key)
{
    tick();
    if (handle_power(key)) return IDLE_POWERED;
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
    if (idle >= OFF_SECONDS && !cfg.always_on) {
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
#define LOCK_FIELD_Y 152

static void lock_clock(void)
{
    draw_bg_band(26, 40);
    draw_clock(30);
}

static void lock_padlock(uint8_t color, uint8_t lift)
{
    draw_bg_band(78, 50);
    draw_padlock(GFX_LCD_WIDTH / 2, 102, color, lift);
}

/* The box is opaque, so it only needs the background behind it when it moves. */
static void lock_field(uint8_t typed, int shake, uint8_t color, bool moved)
{
    if (moved) draw_bg_band(LOCK_FIELD_Y - 2, 32);
    draw_field(typed, LOCK_FIELD_Y, shake, color);
}

static void lock_msg(const char *msg, uint8_t color)
{
    draw_bg_band(188, 14);
    if (msg) {
        text_color(color);
        print_centered(msg, 192);
    }
}

static void render_lock_full(uint8_t typed, const char *msg)
{
    begin_frame();
    draw_status_bar();
    draw_clock(30);
    draw_padlock(GFX_LCD_WIDTH / 2, 102, C_ACCENT, 0);
    text_color(C_WHITE);
    print_centered("Enter Passcode", 138);
    draw_field(typed, LOCK_FIELD_Y, 0, C_WHITE);
    if (msg) {
        text_color(C_ERROR);
        print_centered(msg, 192);
    }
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

        /* always-on display: once dimmed, switch to the low-power clock face */
        if (dimmed && cfg.always_on && !aod_active) {
            n = 0;
            lock_wipe(entry, sizeof entry);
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

enum { M_EXIT, M_LOCK, M_PIN, M_THEME, M_CLOCK, M_AOD, M_REMOVE, M_COUNT };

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
    draw_list(labels, values, M_COUNT, sel, 54, 21, M_REMOVE);
}

/* ---- always-on display settings ---------------------------------------- */

enum { A_ENABLED, A_SIZE, A_BG, A_POS, A_BRIGHT, A_DATE, A_BATT, A_LOCKED,
       A_PREVIEW, A_BACK, A_COUNT };

static void draw_aod_menu(uint8_t sel)
{
    static const char *const labels[A_COUNT] = {
        "Enabled", "Clock Size", "Background", "Position", "Brightness",
        "Show Date", "Show Battery", "Show \"Locked\"", "Preview", "Back"
    };
    char b1[16], b3[16], b4[16], b5[16];
    const char *values[A_COUNT] = { 0 };
    values[A_ENABLED] = cfg.always_on ? "< On >" : "< Off >";
    values[A_SIZE]    = arrows(b1, aod_size_names[cfg.aod_size]);
    values[A_BG]      = arrows(b5, aod_bgs[cfg.aod_bg].name);
    values[A_POS]     = arrows(b3, aod_pos_names[cfg.aod_pos]);
    values[A_BRIGHT]  = arrows(b4, aod_bright_names[cfg.aod_bright]);
    values[A_DATE]    = cfg.aod_show & AOD_SHOW_DATE ? "< On >" : "< Off >";
    values[A_BATT]    = cfg.aod_show & AOD_SHOW_BATTERY ? "< On >" : "< Off >";
    values[A_LOCKED]  = cfg.aod_show & AOD_SHOW_LOCKED ? "< On >" : "< Off >";
    values[A_PREVIEW] = "[ENTER]";
    draw_list(labels, values, A_COUNT, sel, 46, 17, -1);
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
        if (ev == IDLE_POWERED) return true;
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

/* returns true to lock again, false to exit */
static bool settings_menu(void)
{
    static const char *const labels[M_COUNT] = {
        "Exit to OS", "Lock Now", "Change Passcode",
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
        if (ev == IDLE_POWERED) {
            if (changed) save_settings();
            return true;            /* wake up locked */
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
