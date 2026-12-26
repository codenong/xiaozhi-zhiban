/**
 * @file idle_clock.c
 * @brief 待机常显时间与天气界面（优先走原生 libgui.so Canvas 合成器，失败回退 /dev/fb0）
 *
 * 适配智伴 1X (480x800, 16bpp RGB565, owl_backlight max=900)。
 * 配置项位于 /var/upgrade/xiaozhi.ini [display] 节，支持 2s 热重载：
 *   idle_clock_always_on      = 1     (1=常显时间与天气并降到最小亮度, 0=关闭)
 *   idle_clock_theme          = dark  (dark=深色, light=亮色; 默认 dark)
 *   idle_clock_min_brightness = 60    (1~900, 默认 60)
 *   weather_city              =       (留空自动按 IP 定位)
 */

#include "idle_clock.h"
#include "ini_config.h"
#include "http_client.h"
#include "plog.h"

#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#define BL_BASE               "/sys/class/backlight/owl_backlight/"
#define BL_POWER              BL_BASE "bl_power"
#define BL_BRIGHTNESS         BL_BASE "brightness"
#define BL_MAX_BRIGHTNESS     BL_BASE "max_brightness"
#define FB_DEV_PATH           "/dev/fb0"

#define SCREEN_W              480
#define SCREEN_H              800
#define WEATHER_REFRESH_SEC   (30 * 60)
#define WEATHER_RETRY_SEC     (2 * 60)
#define REDRAW_KEEPALIVE_SEC  10

typedef enum {
    W_UNKNOWN = 0,
    W_SUNNY,
    W_CLOUDY,
    W_PARTLY_CLOUDY,
    W_RAIN,
    W_SNOW,
    W_FOG,
    W_STORM
} weather_kind_t;

typedef struct {
    int16_t x0;
    int16_t y0;
    int16_t x1;
    int16_t y1;
} gui_rect_t;

/* libgui.so 动态函数表 */
typedef struct {
    void *handle;
    int  (*wm_share_init)(void);
    int  (*share_init)(void);
    int  (*canvas_create)(gui_rect_t *rect, int trans, int type, int layer);
    int  (*canvas_delete)(int canvas_id);
    int  (*canvas_show)(int canvas_id);
    int  (*canvas_hide)(int canvas_id);
    int  (*canvas_disable_focus)(int canvas_id);
    int  (*canvas_disable_tp)(int canvas_id);
    int  (*dc_get)(int canvas_id);
    void (*dc_release)(int hdc);
    void (*dc_set_color)(int hdc, uint32_t color);
    void (*dc_set_bk_color)(int hdc, uint32_t color);
    void (*dc_clear)(int hdc);
    int  (*dc_fill_rect)(int hdc, int x0, int y0, int x1, int y1);
    int  (*dc_fill_circle)(int hdc, int x, int y, int r);
    void (*dc_set_font_size)(int hdc, int size);
    void (*dc_disp_str_hcenter)(int hdc, const char *s, int x, int y);
    void (*dc_disp_str_at)(int hdc, const char *s, int x, int y);
    void (*screen_update)(void);
    int  ready;
    int  canvas_id;
} libgui_api_t;

static libgui_api_t g_gui = { .canvas_id = -1 };

static int gui_api_init(void)
{
    if (g_gui.handle)
        return g_gui.ready ? 0 : -1;

    g_gui.handle = dlopen("libgui.so", RTLD_LAZY);
    if (!g_gui.handle) {
        PLOG_W("CLOCK", "dlopen libgui.so 失败: %s", dlerror());
        return -1;
    }

    g_gui.wm_share_init        = (int  (*)(void))dlsym(g_gui.handle, "gui_wm_share_init");
    g_gui.share_init           = (int  (*)(void))dlsym(g_gui.handle, "gui_share_init");
    g_gui.canvas_create        = (int  (*)(gui_rect_t *, int, int, int))dlsym(g_gui.handle, "gui_canvas_create");
    g_gui.canvas_delete        = (int  (*)(int))dlsym(g_gui.handle, "gui_canvas_delete");
    g_gui.canvas_show          = (int  (*)(int))dlsym(g_gui.handle, "gui_canvas_show");
    g_gui.canvas_hide          = (int  (*)(int))dlsym(g_gui.handle, "gui_canvas_hide");
    g_gui.canvas_disable_focus = (int  (*)(int))dlsym(g_gui.handle, "gui_canvas_disable_focus");
    g_gui.canvas_disable_tp    = (int  (*)(int))dlsym(g_gui.handle, "gui_canvas_disable_tp");
    g_gui.dc_get               = (int  (*)(int))dlsym(g_gui.handle, "gui_dc_get");
    g_gui.dc_release           = (void (*)(int))dlsym(g_gui.handle, "gui_dc_release");
    g_gui.dc_set_color         = (void (*)(int, uint32_t))dlsym(g_gui.handle, "gui_dc_set_color");
    g_gui.dc_set_bk_color      = (void (*)(int, uint32_t))dlsym(g_gui.handle, "gui_dc_set_background_color");
    g_gui.dc_clear             = (void (*)(int))dlsym(g_gui.handle, "gui_dc_clear");
    g_gui.dc_fill_rect         = (int  (*)(int, int, int, int, int))dlsym(g_gui.handle, "gui_dc_fill_rect");
    g_gui.dc_fill_circle       = (int  (*)(int, int, int, int))dlsym(g_gui.handle, "gui_dc_fill_circle");
    g_gui.dc_set_font_size     = (void (*)(int, int))dlsym(g_gui.handle, "gui_dc_set_font_size");
    g_gui.dc_disp_str_hcenter  = (void (*)(int, const char *, int, int))dlsym(g_gui.handle, "gui_dc_display_string_hcenter_at");
    g_gui.dc_disp_str_at       = (void (*)(int, const char *, int, int))dlsym(g_gui.handle, "gui_dc_display_string_at");
    g_gui.screen_update        = (void (*)(void))dlsym(g_gui.handle, "gui_screen_update");

    if (!g_gui.canvas_create || !g_gui.canvas_show || !g_gui.canvas_hide ||
        !g_gui.dc_get || !g_gui.dc_release || !g_gui.dc_set_color || !g_gui.dc_fill_rect) {
        PLOG_W("CLOCK", "libgui.so 关键符号缺失");
        return -1;
    }

    if (g_gui.wm_share_init) {
        int wr = g_gui.wm_share_init();
        PLOG_I("CLOCK", "gui_wm_share_init -> %d", wr);
    }
    if (g_gui.share_init) {
        int sr = g_gui.share_init();
        PLOG_I("CLOCK", "gui_share_init -> %d", sr);
    }

    gui_rect_t rect = { 0, 0, SCREEN_W - 1, SCREEN_H - 1 };
    int cid = g_gui.canvas_create(&rect, 0, 0, 0);
    if (cid <= 0) {
        cid = g_gui.canvas_create(&rect, 0, 0, 1);
    }
    if (cid <= 0) {
        cid = g_gui.canvas_create(&rect, 0, 1, 0);
    }
    if (cid <= 0) {
        PLOG_W("CLOCK", "gui_canvas_create 失败(cid=%d)，回退 /dev/fb0", cid);
        return -1;
    }

    g_gui.canvas_id = cid;
    g_gui.ready = 1;
    if (g_gui.canvas_disable_focus)
        g_gui.canvas_disable_focus(cid);
    if (g_gui.canvas_disable_tp)
        g_gui.canvas_disable_tp(cid);

    PLOG_I("CLOCK", "libgui Canvas 创建成功: cid=%d", cid);
    return 0;
}

/* emWin 颜色格式 0x00BBGGRR */
static inline uint32_t gui_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    return ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

typedef struct {
    uint32_t g_bg, g_card, g_border, g_fg, g_sub, g_accent, g_sun, g_cloud, g_rain, g_snow, g_storm, g_dim;
    uint16_t f_bg, f_card, f_border, f_fg, f_sub, f_accent, f_sun, f_cloud, f_rain, f_snow, f_storm, f_dim;
} theme_palette_t;

static theme_palette_t get_palette(int is_light)
{
    theme_palette_t p;
    if (is_light) {
        p.g_bg = gui_rgb(243,245,248); p.f_bg = rgb565(243,245,248);
        p.g_card = gui_rgb(255,255,255); p.f_card = rgb565(255,255,255);
        p.g_border = gui_rgb(220,226,234); p.f_border = rgb565(220,226,234);
        p.g_fg = gui_rgb(26,32,44); p.f_fg = rgb565(26,32,44);
        p.g_sub = gui_rgb(90,101,119); p.f_sub = rgb565(90,101,119);
        p.g_accent = gui_rgb(43,108,176); p.f_accent = rgb565(43,108,176);
        p.g_sun = gui_rgb(245,158,11); p.f_sun = rgb565(245,158,11);
        p.g_cloud = gui_rgb(148,163,184); p.f_cloud = rgb565(148,163,184);
        p.g_rain = gui_rgb(49,130,206); p.f_rain = rgb565(49,130,206);
        p.g_snow = gui_rgb(100,181,246); p.f_snow = rgb565(100,181,246);
        p.g_storm = gui_rgb(234,179,8); p.f_storm = rgb565(234,179,8);
        p.g_dim = gui_rgb(232,236,241); p.f_dim = rgb565(232,236,241);
    } else {
        p.g_bg = gui_rgb(13,17,23); p.f_bg = rgb565(13,17,23);
        p.g_card = gui_rgb(22,27,38); p.f_card = rgb565(22,27,38);
        p.g_border = gui_rgb(37,45,61); p.f_border = rgb565(37,45,61);
        p.g_fg = gui_rgb(241,245,249); p.f_fg = rgb565(241,245,249);
        p.g_sub = gui_rgb(139,155,180); p.f_sub = rgb565(139,155,180);
        p.g_accent = gui_rgb(88,166,255); p.f_accent = rgb565(88,166,255);
        p.g_sun = gui_rgb(255,176,32); p.f_sun = rgb565(255,176,32);
        p.g_cloud = gui_rgb(148,163,184); p.f_cloud = rgb565(148,163,184);
        p.g_rain = gui_rgb(88,166,255); p.f_rain = rgb565(88,166,255);
        p.g_snow = gui_rgb(186,230,253); p.f_snow = rgb565(186,230,253);
        p.g_storm = gui_rgb(250,204,21); p.f_storm = rgb565(250,204,21);
        p.g_dim = gui_rgb(24,30,42); p.f_dim = rgb565(24,30,42);
    }
    return p;
}

/* ---- 精简 5x7 ASCII 点阵字体（用于 FB 回退路径与七段辅助） ---- */
static const uint8_t *glyph_5x7(char c)
{
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    switch (c) {
        case '0': { static const uint8_t g[7] = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; return g; }
        case '1': { static const uint8_t g[7] = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; return g; }
        case '2': { static const uint8_t g[7] = {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}; return g; }
        case '3': { static const uint8_t g[7] = {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}; return g; }
        case '4': { static const uint8_t g[7] = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; return g; }
        case '5': { static const uint8_t g[7] = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; return g; }
        case '6': { static const uint8_t g[7] = {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; return g; }
        case '7': { static const uint8_t g[7] = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; return g; }
        case '8': { static const uint8_t g[7] = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; return g; }
        case '9': { static const uint8_t g[7] = {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; return g; }
        case 'A': { static const uint8_t g[7] = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; return g; }
        case 'B': { static const uint8_t g[7] = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; return g; }
        case 'C': { static const uint8_t g[7] = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; return g; }
        case 'D': { static const uint8_t g[7] = {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; return g; }
        case 'E': { static const uint8_t g[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; return g; }
        case 'F': { static const uint8_t g[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; return g; }
        case 'G': { static const uint8_t g[7] = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; return g; }
        case 'H': { static const uint8_t g[7] = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; return g; }
        case 'I': { static const uint8_t g[7] = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; return g; }
        case 'J': { static const uint8_t g[7] = {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}; return g; }
        case 'K': { static const uint8_t g[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11}; return g; }
        case 'L': { static const uint8_t g[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; return g; }
        case 'M': { static const uint8_t g[7] = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; return g; }
        case 'N': { static const uint8_t g[7] = {0x11,0x11,0x19,0x15,0x13,0x11,0x11}; return g; }
        case 'O': { static const uint8_t g[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; return g; }
        case 'P': { static const uint8_t g[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; return g; }
        case 'Q': { static const uint8_t g[7] = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; return g; }
        case 'R': { static const uint8_t g[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; return g; }
        case 'S': { static const uint8_t g[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; return g; }
        case 'T': { static const uint8_t g[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; return g; }
        case 'U': { static const uint8_t g[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; return g; }
        case 'V': { static const uint8_t g[7] = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; return g; }
        case 'W': { static const uint8_t g[7] = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; return g; }
        case 'X': { static const uint8_t g[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; return g; }
        case 'Y': { static const uint8_t g[7] = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; return g; }
        case 'Z': { static const uint8_t g[7] = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; return g; }
        case '-': { static const uint8_t g[7] = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; return g; }
        case '+': { static const uint8_t g[7] = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}; return g; }
        case ':': { static const uint8_t g[7] = {0x00,0x04,0x04,0x00,0x04,0x04,0x00}; return g; }
        case '%': { static const uint8_t g[7] = {0x19,0x19,0x02,0x04,0x08,0x13,0x13}; return g; }
        case '^': { static const uint8_t g[7] = {0x06,0x09,0x09,0x06,0x00,0x00,0x00}; return g; }
        default:  { static const uint8_t g[7] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00}; return g; }
    }
}

/* ---- 七段掩码 ---- */
static const uint8_t SEG_MASK[10] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F
};

/* ---- 统一绘图回调（支持 libgui 与 /dev/fb0 两套后端） ---- */
typedef struct {
    int fd;
    uint8_t *map;
    size_t map_len;
    int width;
    int height;
    int stride;
    int bpp;
} fb_dev_t;

static int fb_open_dev(fb_dev_t *fb)
{
    memset(fb, 0, sizeof(*fb));
    fb->fd = open(FB_DEV_PATH, O_RDWR);
    if (fb->fd < 0) return -1;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    memset(&vinfo, 0, sizeof(vinfo));
    memset(&finfo, 0, sizeof(finfo));
    if (ioctl(fb->fd, FBIOGET_FSCREENINFO, &finfo) != 0 ||
        ioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) != 0) {
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }
    fb->width  = (vinfo.xres > 0) ? (int)vinfo.xres : SCREEN_W;
    fb->height = (vinfo.yres > 0) ? (int)vinfo.yres : SCREEN_H;
    fb->stride = (finfo.line_length > 0) ? (int)finfo.line_length : (fb->width * 2);
    fb->bpp    = (vinfo.bits_per_pixel > 0) ? (int)vinfo.bits_per_pixel : 16;
    fb->map_len = (size_t)finfo.smem_len ? (size_t)finfo.smem_len : (size_t)fb->stride * (size_t)fb->height;
    fb->map = (uint8_t *)mmap(NULL, fb->map_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (fb->map == MAP_FAILED) {
        fb->map = NULL;
        close(fb->fd);
        fb->fd = -1;
        return -1;
    }
    return 0;
}

static void fb_close_dev(fb_dev_t *fb)
{
    if (fb->map) { munmap(fb->map, fb->map_len); fb->map = NULL; }
    if (fb->fd >= 0) { close(fb->fd); fb->fd = -1; }
}

static uint16_t *fb_active_base(fb_dev_t *fb)
{
    struct fb_var_screeninfo vinfo;
    size_t yoff = 0;
    if (ioctl(fb->fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
        size_t off = (size_t)vinfo.yoffset * (size_t)fb->stride;
        if (off + (size_t)fb->height * (size_t)fb->stride <= fb->map_len)
            yoff = off;
    }
    return (uint16_t *)(fb->map + yoff);
}

static void fb_rect(uint16_t *buf, int w, int h, int sp, int x, int y, int rw, int rh, uint16_t c)
{
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + rw > w ? w : x + rw, y1 = y + rh > h ? h : y + rh;
    for (int j = y0; j < y1; j++) {
        uint16_t *row = buf + j * sp;
        for (int i = x0; i < x1; i++) row[i] = c;
    }
}

static void fb_circle(uint16_t *buf, int w, int h, int sp, int cx, int cy, int r, uint16_t c)
{
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r2 && cx + dx >= 0 && cx + dx < w && cy + dy >= 0 && cy + dy < h)
                buf[(cy + dy) * sp + (cx + dx)] = c;
}

static void fb_text(uint16_t *buf, int w, int h, int sp, int x, int y, const char *s, int scale, uint16_t c)
{
    for (int i = 0; s[i]; i++) {
        const uint8_t *g = glyph_5x7(s[i]);
        for (int r = 0; r < 7; r++)
            for (int col = 0; col < 5; col++)
                if (g[r] & (1 << (4 - col)))
                    fb_rect(buf, w, h, sp, x + i * 6 * scale + col * scale, y + r * scale, scale, scale, c);
    }
}

static void fb_text_center(uint16_t *buf, int w, int h, int sp, int cx, int y, const char *s, int scale, uint16_t c)
{
    int len = (int)strlen(s);
    if (len > 0) fb_text(buf, w, h, sp, cx - (len * 6 * scale - scale) / 2, y, s, scale, c);
}

/* ---- 统一后端绘图封装 ---- */
static void gui_rect(int hdc, int x, int y, int rw, int rh, uint32_t c)
{
    g_gui.dc_set_color(hdc, c);
    g_gui.dc_fill_rect(hdc, x, y, x + rw - 1, y + rh - 1);
}

static void gui_circ(int hdc, int cx, int cy, int r, uint32_t c)
{
    if (!g_gui.dc_fill_circle) return;
    g_gui.dc_set_color(hdc, c);
    g_gui.dc_fill_circle(hdc, cx, cy, r);
}

static void gui_text_bitmap(int hdc, int x, int y, const char *s, int scale, uint32_t c)
{
    g_gui.dc_set_color(hdc, c);
    for (int i = 0; s[i]; i++) {
        const uint8_t *g = glyph_5x7(s[i]);
        for (int r = 0; r < 7; r++)
            for (int col = 0; col < 5; col++)
                if (g[r] & (1 << (4 - col))) {
                    int px = x + i * 6 * scale + col * scale;
                    int py = y + r * scale;
                    g_gui.dc_fill_rect(hdc, px, py, px + scale - 1, py + scale - 1);
                }
    }
}

static void gui_text_center(int hdc, int cx, int y, const char *s, int scale, uint32_t c)
{
    int len = (int)strlen(s);
    if (len > 0) gui_text_bitmap(hdc, cx - (len * 6 * scale - scale) / 2, y, s, scale, c);
}

/* ---- 背光读写 ---- */
static int sysfs_read_int(const char *path, int defval)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return defval;
    int v = defval;
    if (fscanf(fp, "%d", &v) != 1) v = defval;
    fclose(fp);
    return v;
}

static void sysfs_write_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    ssize_t n = write(fd, val, strlen(val));
    (void)n;
    close(fd);
}

static void bl_set(int brightness)
{
    char b[16];
    snprintf(b, sizeof(b), "%d", brightness);
    sysfs_write_str(BL_POWER, "0");
    sysfs_write_str(BL_BRIGHTNESS, b);
}

/* ---- 模块状态 ---- */
typedef struct {
    pthread_mutex_t lock;
    pthread_t ui_thread;
    pthread_t weather_thread;
    volatile int running;
    volatile int session_active;
    volatile int force_redraw;

    int dimmed;
    int saved_brightness;
    int max_brightness;

    weather_kind_t w_kind;
    char w_temp[16];
    char w_cond[24];
    char w_hum[16];
    char w_city[48];
    int  w_valid;
    char last_query_city[64];
} idle_clock_ctx_t;

static idle_clock_ctx_t g_ic = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .saved_brightness = 400,
    .max_brightness = 900,
};

static weather_kind_t classify_weather(const char *cond_raw, char *short_out, size_t sz)
{
    if (!cond_raw || !cond_raw[0]) { snprintf(short_out, sz, "UNKNOWN"); return W_UNKNOWN; }
    if (strcasestr(cond_raw, "thunder") || strcasestr(cond_raw, "storm")) { snprintf(short_out, sz, "STORM"); return W_STORM; }
    if (strcasestr(cond_raw, "snow") || strcasestr(cond_raw, "sleet") || strcasestr(cond_raw, "blizzard")) { snprintf(short_out, sz, "SNOW"); return W_SNOW; }
    if (strcasestr(cond_raw, "rain") || strcasestr(cond_raw, "drizzle") || strcasestr(cond_raw, "shower")) { snprintf(short_out, sz, "RAIN"); return W_RAIN; }
    if (strcasestr(cond_raw, "fog") || strcasestr(cond_raw, "mist") || strcasestr(cond_raw, "haze")) { snprintf(short_out, sz, "FOG"); return W_FOG; }
    if (strcasestr(cond_raw, "partly") || strcasestr(cond_raw, "few")) { snprintf(short_out, sz, "PARTLY"); return W_PARTLY_CLOUDY; }
    if (strcasestr(cond_raw, "cloud") || strcasestr(cond_raw, "overcast")) { snprintf(short_out, sz, "CLOUDY"); return W_CLOUDY; }
    if (strcasestr(cond_raw, "sun") || strcasestr(cond_raw, "clear")) { snprintf(short_out, sz, "SUNNY"); return W_SUNNY; }
    snprintf(short_out, sz, "CLEAR");
    return W_CLOUDY;
}

static int fetch_weather_once(const char *city)
{
    char url[256];
    if (city && city[0])
        snprintf(url, sizeof(url), "http://wttr.in/%s?format=%%C|%%t|%%h", city);
    else
        snprintf(url, sizeof(url), "http://wttr.in/?format=%%C|%%t|%%h");

    http_response_t resp;
    memset(&resp, 0, sizeof(resp));
    int ret = http_get(url, "User-Agent: curl/7.68.0\r\n", &resp);
    if (ret != 0 || resp.status_code != 200 || !resp.body || resp.body_len == 0) {
        PLOG_W("CLOCK", "天气拉取失败 (ret=%d, status=%d)", ret, resp.status_code);
        http_response_free(&resp);
        return -1;
    }

    char line[128];
    size_t n = resp.body_len < sizeof(line) - 1 ? resp.body_len : sizeof(line) - 1;
    memcpy(line, resp.body, n);
    line[n] = '\0';
    http_response_free(&resp);

    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' '))
        line[--n] = '\0';

    char *p1 = strchr(line, '|');
    if (!p1) return -1;
    *p1++ = '\0';
    char *p2 = strchr(p1, '|');
    if (!p2) return -1;
    *p2++ = '\0';

    char temp_clean[16] = {0};
    int ti = 0;
    for (int i = 0; p1[i] && ti < (int)sizeof(temp_clean) - 1; i++) {
        if (i == 0 && p1[i] == '+') continue;
        if ((unsigned char)p1[i] == 0xC2 && (unsigned char)p1[i + 1] == 0xB0) {
            temp_clean[ti++] = '^';
            i++;
            continue;
        }
        temp_clean[ti++] = p1[i];
    }

    char cond_short[24] = {0};
    weather_kind_t wk = classify_weather(line, cond_short, sizeof(cond_short));

    pthread_mutex_lock(&g_ic.lock);
    g_ic.w_kind = wk;
    snprintf(g_ic.w_cond, sizeof(g_ic.w_cond), "%s", cond_short);
    snprintf(g_ic.w_temp, sizeof(g_ic.w_temp), "%s", temp_clean[0] ? temp_clean : "--");
    snprintf(g_ic.w_hum, sizeof(g_ic.w_hum), "%s", p2[0] ? p2 : "--");
    snprintf(g_ic.w_city, sizeof(g_ic.w_city), "%s", (city && city[0]) ? city : "LOCAL");
    g_ic.w_valid = 1;
    g_ic.force_redraw = 1;
    pthread_mutex_unlock(&g_ic.lock);

    PLOG_I("CLOCK", "天气更新: %s %s %s (hum=%s)", g_ic.w_city, cond_short, temp_clean, p2);
    return 0;
}

static void *weather_thread_func(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "clk_weather", 0, 0, 0);
    sleep(8);
    time_t next_fetch = 0;

    while (g_ic.running) {
        char city[64] = {0};
        ini_cfg_get_weather_city(city, sizeof(city));
        time_t now = time(NULL);
        int city_changed = (strcmp(city, g_ic.last_query_city) != 0);
        if (ini_cfg_get_idle_clock_always_on() && (city_changed || now >= next_fetch)) {
            snprintf(g_ic.last_query_city, sizeof(g_ic.last_query_city), "%s", city);
            next_fetch = now + (fetch_weather_once(city) == 0 ? WEATHER_REFRESH_SEC : WEATHER_RETRY_SEC);
        }
        sleep(5);
    }
    return NULL;
}

static void render_via_libgui(int is_light, int min_bl)
{
    int hdc = g_gui.dc_get(g_gui.canvas_id);
    if (hdc <= 0) {
        PLOG_W("CLOCK", "gui_dc_get(%d) 失败: hdc=%d", g_gui.canvas_id, hdc);
        return;
    }

    theme_palette_t p = get_palette(is_light);
    if (g_gui.dc_set_bk_color) g_gui.dc_set_bk_color(hdc, p.g_bg);
    if (g_gui.dc_clear) g_gui.dc_clear(hdc);
    else gui_rect(hdc, 0, 0, SCREEN_W, SCREEN_H, p.g_bg);

    /* 顶部状态条 */
    gui_rect(hdc, 140, 42, 200, 36, p.g_card);
    gui_text_center(hdc, SCREEN_W / 2, 53, "XIAOZHI", 2, p.g_accent);

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    static const char *WDAY[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    char date_str[32];
    snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d  %s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             (tmv.tm_wday >= 0 && tmv.tm_wday < 7) ? WDAY[tmv.tm_wday] : "");
    gui_text_center(hdc, SCREEN_W / 2, 128, date_str, 3, p.g_sub);

    /* 七段数码管时钟 */
    int dw = 84, dh = 156, thick = 16, gap_d = 16, cw = 24;
    int total_w = 4 * dw + 2 * gap_d + cw + 16;
    int sx = (SCREEN_W - total_w) / 2, sy = 195;
    int digits[4] = { tmv.tm_hour / 10, tmv.tm_hour % 10, tmv.tm_min / 10, tmv.tm_min % 10 };
    int xs[4] = { sx, sx + dw + gap_d, sx + 2 * dw + gap_d + 16 + cw, sx + 3 * dw + 2 * gap_d + 16 + cw };
    for (int d = 0; d < 4; d++) {
        uint8_t m = SEG_MASK[digits[d]];
        int x = xs[d], hlen = dw - 2 * thick - 6, vlen = dh / 2 - thick - 3;
        gui_rect(hdc, x + thick + 3, sy, hlen, thick, (m & 0x01) ? p.g_fg : p.g_dim);
        gui_rect(hdc, x + dw - thick, sy + thick / 2 + 3, thick, vlen, (m & 0x02) ? p.g_fg : p.g_dim);
        gui_rect(hdc, x + dw - thick, sy + dh / 2 + 3, thick, vlen, (m & 0x04) ? p.g_fg : p.g_dim);
        gui_rect(hdc, x + thick + 3, sy + dh - thick, hlen, thick, (m & 0x08) ? p.g_fg : p.g_dim);
        gui_rect(hdc, x, sy + dh / 2 + 3, thick, vlen, (m & 0x10) ? p.g_fg : p.g_dim);
        gui_rect(hdc, x, sy + thick / 2 + 3, thick, vlen, (m & 0x20) ? p.g_fg : p.g_dim);
        gui_rect(hdc, x + thick + 3, sy + dh / 2 - thick / 2, hlen, thick, (m & 0x40) ? p.g_fg : p.g_dim);
    }
    int cx_colon = sx + 2 * dw + gap_d + 8 + cw / 2;
    gui_circ(hdc, cx_colon, sy + dh / 3, 8, p.g_accent);
    gui_circ(hdc, cx_colon, sy + (2 * dh) / 3, 8, p.g_accent);

    /* 分隔线 + 天气卡片 */
    gui_rect(hdc, 64, 405, SCREEN_W - 128, 2, p.g_border);
    int card_x = 34, card_y = 445, card_w = SCREEN_W - 68, card_h = 230;
    gui_rect(hdc, card_x, card_y, card_w, card_h, p.g_border);
    gui_rect(hdc, card_x + 2, card_y + 2, card_w - 4, card_h - 4, p.g_card);

    weather_kind_t wk;
    char w_temp[16], w_cond[24], w_hum[16], w_city[48];
    pthread_mutex_lock(&g_ic.lock);
    wk = g_ic.w_kind;
    snprintf(w_temp, sizeof(w_temp), "%s", g_ic.w_temp[0] ? g_ic.w_temp : "--");
    snprintf(w_cond, sizeof(w_cond), "%s", g_ic.w_cond[0] ? g_ic.w_cond : "LOADING");
    snprintf(w_hum, sizeof(w_hum), "HUM %s", g_ic.w_hum[0] ? g_ic.w_hum : "--");
    snprintf(w_city, sizeof(w_city), "%s", g_ic.w_city[0] ? g_ic.w_city : "LOCAL");
    pthread_mutex_unlock(&g_ic.lock);

    /* 简洁几何天气图标 */
    int icx = card_x + 92, icy = card_y + card_h / 2;
    if (wk == W_SUNNY) {
        gui_circ(hdc, icx, icy, 26, p.g_sun);
    } else if (wk == W_RAIN) {
        gui_circ(hdc, icx - 16, icy - 4, 20, p.g_cloud);
        gui_circ(hdc, icx + 12, icy - 8, 24, p.g_cloud);
        gui_rect(hdc, icx - 18, icy + 22, 6, 18, p.g_rain);
        gui_rect(hdc, icx,      icy + 26, 6, 18, p.g_rain);
        gui_rect(hdc, icx + 18, icy + 22, 6, 18, p.g_rain);
    } else if (wk == W_SNOW) {
        gui_circ(hdc, icx - 16, icy - 4, 20, p.g_cloud);
        gui_circ(hdc, icx + 12, icy - 8, 24, p.g_cloud);
        gui_circ(hdc, icx - 16, icy + 28, 5, p.g_snow);
        gui_circ(hdc, icx + 12, icy + 28, 5, p.g_snow);
    } else if (wk == W_FOG) {
        gui_rect(hdc, icx - 32, icy - 14, 64, 7, p.g_cloud);
        gui_rect(hdc, icx - 26, icy,      52, 7, p.g_cloud);
        gui_rect(hdc, icx - 32, icy + 14, 64, 7, p.g_cloud);
    } else {
        gui_circ(hdc, icx + 14, icy - 16, 18, p.g_sun);
        gui_circ(hdc, icx - 16, icy + 6, 20, p.g_cloud);
        gui_circ(hdc, icx + 10, icy, 22, p.g_cloud);
    }

    int tx = card_x + 178;
    gui_text_bitmap(hdc, tx, card_y + 42, w_temp, 6, p.g_fg);
    gui_text_bitmap(hdc, tx, card_y + 114, w_cond, 3, p.g_accent);
    gui_text_bitmap(hdc, tx, card_y + 156, w_hum, 2, p.g_sub);
    gui_text_bitmap(hdc, tx, card_y + 186, w_city, 2, p.g_sub);

    char foot[48];
    snprintf(foot, sizeof(foot), "%s  BL %d  GUI", is_light ? "LIGHT" : "DARK", min_bl);
    gui_text_center(hdc, SCREEN_W / 2, 735, foot, 2, p.g_sub);

    g_gui.dc_release(hdc);
    if (g_gui.screen_update) g_gui.screen_update();
}

static void render_via_fb(fb_dev_t *fb, int is_light, int min_bl)
{
    if (!fb || !fb->map || fb->bpp != 16) return;
    uint16_t *base = fb_active_base(fb);
    int w = fb->width, h = fb->height, sp = fb->stride / 2;
    theme_palette_t p = get_palette(is_light);

    fb_rect(base, w, h, sp, 0, 0, w, h, p.f_bg);
    fb_rect(base, w, h, sp, 140, 42, 200, 36, p.f_card);
    fb_text_center(base, w, h, sp, w / 2, 53, "XIAOZHI", 2, p.f_accent);

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    static const char *WDAY[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    char date_str[32];
    snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d  %s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             (tmv.tm_wday >= 0 && tmv.tm_wday < 7) ? WDAY[tmv.tm_wday] : "");
    fb_text_center(base, w, h, sp, w / 2, 128, date_str, 3, p.f_sub);

    int dw = 84, dh = 156, thick = 16, gap_d = 16, cw = 24;
    int total_w = 4 * dw + 2 * gap_d + cw + 16;
    int sx = (w - total_w) / 2, sy = 195;
    int digits[4] = { tmv.tm_hour / 10, tmv.tm_hour % 10, tmv.tm_min / 10, tmv.tm_min % 10 };
    int xs[4] = { sx, sx + dw + gap_d, sx + 2 * dw + gap_d + 16 + cw, sx + 3 * dw + 2 * gap_d + 16 + cw };
    for (int d = 0; d < 4; d++) {
        uint8_t m = SEG_MASK[digits[d]];
        int x = xs[d], hlen = dw - 2 * thick - 6, vlen = dh / 2 - thick - 3;
        fb_rect(base, w, h, sp, x + thick + 3, sy, hlen, thick, (m & 0x01) ? p.f_fg : p.f_dim);
        fb_rect(base, w, h, sp, x + dw - thick, sy + thick / 2 + 3, thick, vlen, (m & 0x02) ? p.f_fg : p.f_dim);
        fb_rect(base, w, h, sp, x + dw - thick, sy + dh / 2 + 3, thick, vlen, (m & 0x04) ? p.f_fg : p.f_dim);
        fb_rect(base, w, h, sp, x + thick + 3, sy + dh - thick, hlen, thick, (m & 0x08) ? p.f_fg : p.f_dim);
        fb_rect(base, w, h, sp, x, sy + dh / 2 + 3, thick, vlen, (m & 0x10) ? p.f_fg : p.f_dim);
        fb_rect(base, w, h, sp, x, sy + thick / 2 + 3, thick, vlen, (m & 0x20) ? p.f_fg : p.f_dim);
        fb_rect(base, w, h, sp, x + thick + 3, sy + dh / 2 - thick / 2, hlen, thick, (m & 0x40) ? p.f_fg : p.f_dim);
    }
    int cx_colon = sx + 2 * dw + gap_d + 8 + cw / 2;
    fb_circle(base, w, h, sp, cx_colon, sy + dh / 3, 8, p.f_accent);
    fb_circle(base, w, h, sp, cx_colon, sy + (2 * dh) / 3, 8, p.f_accent);

    fb_rect(base, w, h, sp, 64, 405, w - 128, 2, p.f_border);
    int card_x = 34, card_y = 445, card_w = w - 68, card_h = 230;
    fb_rect(base, w, h, sp, card_x, card_y, card_w, card_h, p.f_border);
    fb_rect(base, w, h, sp, card_x + 2, card_y + 2, card_w - 4, card_h - 4, p.f_card);

    char w_temp[16], w_cond[24], w_hum[16], w_city[48];
    pthread_mutex_lock(&g_ic.lock);
    snprintf(w_temp, sizeof(w_temp), "%s", g_ic.w_temp[0] ? g_ic.w_temp : "--");
    snprintf(w_cond, sizeof(w_cond), "%s", g_ic.w_cond[0] ? g_ic.w_cond : "LOADING");
    snprintf(w_hum, sizeof(w_hum), "HUM %s", g_ic.w_hum[0] ? g_ic.w_hum : "--");
    snprintf(w_city, sizeof(w_city), "%s", g_ic.w_city[0] ? g_ic.w_city : "LOCAL");
    pthread_mutex_unlock(&g_ic.lock);

    int tx = card_x + 178;
    fb_text(base, w, h, sp, tx, card_y + 42, w_temp, 6, p.f_fg);
    fb_text(base, w, h, sp, tx, card_y + 114, w_cond, 3, p.f_accent);
    fb_text(base, w, h, sp, tx, card_y + 156, w_hum, 2, p.f_sub);
    fb_text(base, w, h, sp, tx, card_y + 186, w_city, 2, p.f_sub);

    char foot[48];
    snprintf(foot, sizeof(foot), "%s  BL %d  FB", is_light ? "LIGHT" : "DARK", min_bl);
    fb_text_center(base, w, h, sp, w / 2, 735, foot, 2, p.f_sub);
}

static void *ui_thread_func(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "idle_clock", 0, 0, 0);

    fb_dev_t fb;
    memset(&fb, 0, sizeof(fb));
    fb.fd = -1;

    int gui_shown = 0;
    int last_min = -1;
    int last_light = -1;
    time_t last_draw_ts = 0;

    gui_api_init();

    while (g_ic.running) {
        int always_on = ini_cfg_get_idle_clock_always_on();
        int min_bl = ini_cfg_get_idle_clock_min_brightness();
        if (min_bl < 1) min_bl = 1;
        if (min_bl > g_ic.max_brightness) min_bl = g_ic.max_brightness;

        char theme[16] = {0};
        ini_cfg_get_idle_clock_theme(theme, sizeof(theme));
        int is_light = (strcasecmp(theme, "light") == 0) ? 1 : 0;

        int want_idle_ui = (always_on && !g_ic.session_active);

        if (want_idle_ui) {
            if (!g_ic.dimmed) {
                int cur = sysfs_read_int(BL_BRIGHTNESS, 400);
                if (cur > min_bl) g_ic.saved_brightness = cur;
                bl_set(min_bl);
                g_ic.dimmed = 1;
                g_ic.force_redraw = 1;
                PLOG_I("CLOCK", "进入待机常显 (saved_bl=%d -> min_bl=%d, theme=%s, backend=%s)",
                       g_ic.saved_brightness, min_bl, is_light ? "light" : "dark",
                       g_gui.ready ? "libgui" : "fb0");
            }

            if (g_gui.ready && !gui_shown) {
                g_gui.canvas_show(g_gui.canvas_id);
                gui_shown = 1;
            }

            time_t now = time(NULL);
            struct tm tmv;
            localtime_r(&now, &tmv);

            if (g_ic.force_redraw || tmv.tm_min != last_min || is_light != last_light ||
                (now - last_draw_ts) >= REDRAW_KEEPALIVE_SEC) {
                g_ic.force_redraw = 0;
                last_min = tmv.tm_min;
                last_light = is_light;
                last_draw_ts = now;

                if (g_gui.ready) {
                    render_via_libgui(is_light, min_bl);
                } else {
                    if (fb.fd < 0 && fb_open_dev(&fb) != 0) {
                        sleep(3);
                        continue;
                    }
                    render_via_fb(&fb, is_light, min_bl);
                }
            }
        } else {
            if (g_gui.ready && gui_shown) {
                g_gui.canvas_hide(g_gui.canvas_id);
                gui_shown = 0;
            }
            if (g_ic.dimmed) {
                int restore = g_ic.saved_brightness > min_bl ? g_ic.saved_brightness : 400;
                bl_set(restore);
                g_ic.dimmed = 0;
                PLOG_I("CLOCK", "退出待机常显，恢复亮度 %d", restore);
            }
            if (fb.fd >= 0) fb_close_dev(&fb);
            last_min = -1;
        }

        sleep(1);
    }

    if (g_gui.ready && gui_shown) g_gui.canvas_hide(g_gui.canvas_id);
    if (g_gui.ready && g_gui.canvas_delete && g_gui.canvas_id > 0)
        g_gui.canvas_delete(g_gui.canvas_id);
    if (g_ic.dimmed) {
        bl_set(g_ic.saved_brightness > 0 ? g_ic.saved_brightness : 400);
        g_ic.dimmed = 0;
    }
    if (fb.fd >= 0) fb_close_dev(&fb);
    return NULL;
}

void idle_clock_start(void)
{
    if (g_ic.running) return;
    int mb = sysfs_read_int(BL_MAX_BRIGHTNESS, 900);
    g_ic.max_brightness = (mb > 0) ? mb : 900;
    int cur = sysfs_read_int(BL_BRIGHTNESS, 400);
    g_ic.saved_brightness = (cur > 0) ? cur : 400;
    g_ic.running = 1;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&g_ic.ui_thread, &attr, ui_thread_func, NULL) != 0) {
        PLOG_E("CLOCK", "UI 线程创建失败");
        g_ic.running = 0;
        pthread_attr_destroy(&attr);
        return;
    }
    pthread_create(&g_ic.weather_thread, &attr, weather_thread_func, NULL);
    pthread_attr_destroy(&attr);

    PLOG_I("CLOCK", "idle_clock 已启动 (always_on=%d, max_bl=%d, min_bl=%d)",
           ini_cfg_get_idle_clock_always_on(), g_ic.max_brightness,
           ini_cfg_get_idle_clock_min_brightness());
}

void idle_clock_set_session(int active)
{
    g_ic.session_active = active ? 1 : 0;
    if (active) {
        if (g_gui.ready && g_gui.canvas_id > 0)
            g_gui.canvas_hide(g_gui.canvas_id);
        if (g_ic.dimmed) {
            int restore = g_ic.saved_brightness > 0 ? g_ic.saved_brightness : 400;
            bl_set(restore);
            g_ic.dimmed = 0;
            PLOG_I("CLOCK", "会话开始，恢复亮度 %d", restore);
        }
    } else {
        g_ic.force_redraw = 1;
    }
}

void idle_clock_force_redraw(void)
{
    g_ic.force_redraw = 1;
}
