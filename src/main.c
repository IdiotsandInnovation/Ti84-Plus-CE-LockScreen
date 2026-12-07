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
#include <string.h>
#include <stdlib.h>
#include <sys/lcd.h>
#include <sys/power.h>
#include <sys/rtc.h>
#include <sys/timers.h>
#include <ti/getcsc.h>

/* ---- assembly routines (lowlevel.asm) ------------------------------------- */
unsigned int lock_hash(const void *data, uint8_t len, unsigned int seed);
void lock_wipe(void *data, uint8_t len);
void lock_power_off(void);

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
} settings_t;

static settings_t cfg;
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
    if (f) {
        ok = ti_Read(&cfg, sizeof cfg, 1, f) == 1 &&
             cfg.magic == SETTINGS_MAGIC &&
             cfg.pin_len >= PIN_MIN && cfg.pin_len <= PIN_MAX;
        ti_Close(f);
    }
    if (cfg.theme >= NUM_THEMES) cfg.theme = 0;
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
 * Reading the battery is slow (the boot code measures the voltage with
 * built-in delays), so it's read at most once a minute.
 */
static uint8_t batt_level, batt_charging;
static unsigned int batt_time;
static bool batt_valid;

static void draw_battery(int x, int y)
{
    if (!batt_valid || uptime - batt_time >= 60) {
        batt_level = boot_GetBatteryStatus(); /* 0..4 */
        batt_charging = boot_BatteryCharging();
        batt_time = uptime;
        batt_valid = true;
    }
    uint8_t level = batt_level > 4 ? 4 : batt_level;
    uint8_t fill = level <= 1 ? C_ERROR : C_WHITE;

    gfx_SetColor(C_WHITE);
    gfx_Rectangle_NoClip(x, y, 22, 11);
    gfx_FillRectangle_NoClip(x + 22, y + 3, 2, 5);
    if (level) {
        gfx_SetColor(fill);
        gfx_FillRectangle_NoClip(x + 2, y + 2, level * 18 / 4, 7);
    }
    if (batt_charging) {
        text_color(C_OK);
        gfx_PrintStringXY("+", x - 10, y + 2);
    }
}

static void draw_status_bar(void)
{
    uint8_t day, month;
    uint16_t year;
    char buf[32];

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

static void draw_clock(int y)
{
    uint8_t s, m, h;
    char buf[8];
    const char *suffix = NULL;

    boot_GetTime(&s, &m, &h);
    if (!cfg.clock24) {
        suffix = h >= 12 ? "PM" : "AM";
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

static void undim(void)
{
    lcd_BacklightLevel = saved_backlight;
    if (dimmed) {
        boot_Set48MHzModeI();
        dimmed = false;
    }
}

/* Dim the backlight and drop the CPU from 48 MHz to 6 MHz while idle. */
static void dim(void)
{
    /* two thirds of the way from the user's brightness to the darkest */
    lcd_BacklightLevel = (uint8_t)(saved_backlight + (255 - saved_backlight) * 2 / 3);
    boot_Set6MHzModeI();
    dimmed = true;
}

/* Turn the calculator "off" until [ON] is pressed (see lowlevel.asm). */
static void power_off(void)
{
    second_armed = false;
    undim();                        /* lock_power_off restores this level */
    boot_Set6MHzModeI();
    lock_power_off();               /* returns when ON is pressed again */
    boot_Set48MHzModeI();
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
 * [2nd][ON], dims after DIM_SECONDS idle and turns off after OFF_SECONDS.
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
    if (idle >= OFF_SECONDS) {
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
        uint8_t ev = idle_update(key);
        /* [2nd] toggles 2nd and any other key clears it: redraw the tag */
        if (second_armed != prev_armed) redraw |= R_STATUS;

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

enum { M_EXIT, M_LOCK, M_PIN, M_THEME, M_CLOCK, M_REMOVE, M_COUNT };

static void draw_menu(const char *const labels[M_COUNT], uint8_t sel)
{
    const int px = 40, py = 60, pw = 240, rowh = 22;
    gfx_SetColor(C_PANEL);
    gfx_FillRectangle_NoClip(px, py, pw, rowh * M_COUNT + 8);
    gfx_SetColor(C_ACCENT);
    gfx_Rectangle_NoClip(px, py, pw, rowh * M_COUNT + 8);

    for (uint8_t i = 0; i < M_COUNT; i++) {
        int y = py + 4 + i * rowh;
        if (i == sel) {
            gfx_SetColor(C_SELECT);
            gfx_FillRectangle_NoClip(px + 4, y, pw - 8, rowh);
        }
        uint8_t fg = i == sel ? C_DARK : (i == M_REMOVE ? C_ERROR : C_WHITE);
        text_color(fg);
        gfx_PrintStringXY(labels[i], px + 14, y + 7);

        const char *val = NULL;
        char buf[16];
        if (i == M_THEME) {
            strcpy(buf, "< ");
            strcat(buf, themes[cfg.theme].name);
            strcat(buf, " >");
            val = buf;
        } else if (i == M_CLOCK) {
            val = cfg.clock24 ? "< 24-hour >" : "< 12-hour >";
        }
        if (val) {
            gfx_PrintStringXY(val, px + pw - 14 - (int)gfx_GetStringWidth(val), y + 7);
        }
    }
}

/* returns true to lock again, false to exit */
static bool settings_menu(void)
{
    static const char *const labels[M_COUNT] = {
        "Exit to OS", "Lock Now", "Change Passcode",
        "Theme", "Clock", "Remove Passcode"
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
        if (ev == IDLE_POWERED) {
            if (changed) save_settings();
            return true;            /* wake up locked */
        }
        if (ev == IDLE_WOKE) continue;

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
