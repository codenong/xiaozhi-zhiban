/**
 * @file idle_clock.c
 * @brief 待机常显时间与天气界面（直写 /dev/fb0 RGB565 + 双主题 + 自动最小背光）
 *
 * 适配智伴 1X (480x800, 16bpp RGB565, stride=960, owl_backlight max=900)。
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
    uint16_t bg;
    uint16_t card;
    uint16_t border;
    uint16_t text_primary;
    uint16_t text_secondary;
    uint16_t accent;
    uint16_t sun;
    uint16_t cloud;
    uint16_t rain;
    uint16_t snow;
    uint16_t storm;
    uint16_t seg_dim;
} theme_palette_t;

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static theme_palette_t get_palette(int is_light)
{
    theme_palette_t p;
    if (is_light) {
        p.bg             = rgb565(243, 245, 248);
        p.card           = rgb565(255, 255, 255);
        p.border         = rgb565(220, 226, 234);
        p.text_primary   = rgb565(26, 32, 44);
        p.text_secondary = rgb565(90, 101, 119);
        p.accent         = rgb565(43, 108, 176);
        p.sun            = rgb565(245, 158, 11);
        p.cloud          = rgb565(148, 163, 184);
        p.rain           = rgb565(49, 130, 206);
        p.snow           = rgb565(100, 181, 246);
        p.storm          = rgb565(234, 179, 8);
        p.seg_dim        = rgb565(232, 236, 241);
    } else {
        p.bg             = rgb565(13, 17, 23);
        p.card           = rgb565(22, 27, 38);
        p.border         = rgb565(37, 45, 61);
        p.text_primary   = rgb565(241, 245, 249);
        p.text_secondary = rgb565(139, 155, 180);
        p.accent         = rgb565(88, 166, 255);
        p.sun            = rgb565(255, 176, 32);
        p.cloud          = rgb565(148, 163, 184);
        p.rain           = rgb565(88, 166, 255);
        p.snow           = rgb565(186, 230, 253);
        p.storm          = rgb565(250, 204, 21);
        p.seg_dim        = rgb565(24, 30, 42);
    }
    return p;
}

/* ---- 精简 5x7 ASCII 点阵字体（仅覆盖时间/日期/天气常用字符） ---- */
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
        case '/': { static const uint8_t g[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10}; return g; }
        case '%': { static const uint8_t g[7] = {0x19,0x19,0x02,0x04,0x08,0x13,0x13}; return g; }
        case '.': { static const uint8_t g[7] = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; return g; }
        case '^': { static const uint8_t g[7] = {0x06,0x09,0x09,0x06,0x00,0x00,0x00}; return g; } /* 用作 ° */
        default:  { static const uint8_t g[7] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00}; return g; }
    }
}

/* ---- 帧缓冲绘制工具 ---- */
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
    if (fb->fd < 0)
        return -1;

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

    fb->width  = (vinfo.xres > 0) ? (int)vinfo.xres : 480;
    fb->height = (vinfo.yres > 0) ? (int)vinfo.yres : 800;
    fb->stride = (finfo.line_length > 0) ? (int)finfo.line_length : (fb->width * 2);
    fb->bpp    = (vinfo.bits_per_pixel > 0) ? (int)vinfo.bits_per_pixel : 16;
    fb->map_len = (size_t)finfo.smem_len;
    if (fb->map_len == 0)
        fb->map_len = (size_t)fb->stride * (size_t)fb->height;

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
    if (fb->map) {
        munmap(fb->map, fb->map_len);
        fb->map = NULL;
    }
    if (fb->fd >= 0) {
        close(fb->fd);
        fb->fd = -1;
    }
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

static inline void draw_px(uint16_t *buf, int w, int h, int stride_px, int x, int y, uint16_t c)
{
    if (x >= 0 && x < w && y >= 0 && y < h)
        buf[y * stride_px + x] = c;
}

static void draw_rect(uint16_t *buf, int w, int h, int stride_px,
                      int x, int y, int rw, int rh, uint16_t c)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = (x + rw > w) ? w : (x + rw);
    int y1 = (y + rh > h) ? h : (y + rh);
    for (int j = y0; j < y1; j++) {
        uint16_t *row = buf + j * stride_px;
        for (int i = x0; i < x1; i++)
            row[i] = c;
    }
}

static void draw_circle(uint16_t *buf, int w, int h, int stride_px,
                        int cx, int cy, int r, uint16_t c)
{
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        for (int dx = -r; dx <= r; dx++) {
            if (dx * dx + dy * dy <= r2)
                draw_px(buf, w, h, stride_px, cx + dx, cy + dy, c);
        }
    }
}

static void draw_round_rect(uint16_t *buf, int w, int h, int stride_px,
                            int x, int y, int rw, int rh, int r, uint16_t c)
{
    draw_rect(buf, w, h, stride_px, x + r, y, rw - 2 * r, rh, c);
    draw_rect(buf, w, h, stride_px, x, y + r, rw, rh - 2 * r, c);
    draw_circle(buf, w, h, stride_px, x + r, y + r, r, c);
    draw_circle(buf, w, h, stride_px, x + rw - r - 1, y + r, r, c);
    draw_circle(buf, w, h, stride_px, x + r, y + rh - r - 1, r, c);
    draw_circle(buf, w, h, stride_px, x + rw - r - 1, y + rh - r - 1, r, c);
}

static void draw_char(uint16_t *buf, int w, int h, int stride_px,
                      int x, int y, char ch, int scale, uint16_t c)
{
    const uint8_t *g = glyph_5x7(ch);
    for (int r = 0; r < 7; r++) {
        for (int col = 0; col < 5; col++) {
            if (g[r] & (1 << (4 - col)))
                draw_rect(buf, w, h, stride_px, x + col * scale, y + r * scale, scale, scale, c);
        }
    }
}

static void draw_text(uint16_t *buf, int w, int h, int stride_px,
                      int x, int y, const char *s, int scale, uint16_t c)
{
    int step = 6 * scale;
    for (int i = 0; s[i]; i++) {
        draw_char(buf, w, h, stride_px, x + i * step, y, s[i], scale, c);
    }
}

static void draw_text_centered(uint16_t *buf, int w, int h, int stride_px,
                               int cx, int y, const char *s, int scale, uint16_t c)
{
    int len = (int)strlen(s);
    if (len <= 0) return;
    int tw = len * 6 * scale - scale;
    draw_text(buf, w, h, stride_px, cx - tw / 2, y, s, scale, c);
}

/* ---- 大号圆角七段数码管数字 ---- */
static const uint8_t SEG_MASK[10] = {
    0x3F, /* 0: A B C D E F */
    0x06, /* 1: B C */
    0x5B, /* 2: A B D E G */
    0x4F, /* 3: A B C D G */
    0x66, /* 4: B C F G */
    0x6D, /* 5: A C D F G */
    0x7D, /* 6: A C D E F G */
    0x07, /* 7: A B C */
    0x7F, /* 8: A B C D E F G */
    0x6F  /* 9: A B C D F G */
};

static void draw_7seg_digit(uint16_t *buf, int w, int h, int stride_px,
                            int x, int y, int dw, int dh, int thick,
                            int digit, uint16_t fg, uint16_t dim)
{
    uint8_t m = (digit >= 0 && digit <= 9) ? SEG_MASK[digit] : 0;
    int gap = 3;
    int r = thick / 2;
    int mid_y = y + dh / 2 - thick / 2;
    int hlen = dw - 2 * thick - 2 * gap;
    int vlen = dh / 2 - thick - gap;

    /* A: top */
    draw_round_rect(buf, w, h, stride_px, x + thick + gap, y, hlen, thick, r, (m & 0x01) ? fg : dim);
    /* B: top-right */
    draw_round_rect(buf, w, h, stride_px, x + dw - thick, y + thick / 2 + gap, thick, vlen, r, (m & 0x02) ? fg : dim);
    /* C: bottom-right */
    draw_round_rect(buf, w, h, stride_px, x + dw - thick, y + dh / 2 + gap, thick, vlen, r, (m & 0x04) ? fg : dim);
    /* D: bottom */
    draw_round_rect(buf, w, h, stride_px, x + thick + gap, y + dh - thick, hlen, thick, r, (m & 0x08) ? fg : dim);
    /* E: bottom-left */
    draw_round_rect(buf, w, h, stride_px, x, y + dh / 2 + gap, thick, vlen, r, (m & 0x10) ? fg : dim);
    /* F: top-left */
    draw_round_rect(buf, w, h, stride_px, x, y + thick / 2 + gap, thick, vlen, r, (m & 0x20) ? fg : dim);
    /* G: middle */
    draw_round_rect(buf, w, h, stride_px, x + thick + gap, mid_y, hlen, thick, r, (m & 0x40) ? fg : dim);
}

/* ---- 几何天气图标 ---- */
static void draw_cloud(uint16_t *buf, int w, int h, int stride_px, int cx, int cy, uint16_t c)
{
    draw_circle(buf, w, h, stride_px, cx - 22, cy + 6, 18, c);
    draw_circle(buf, w, h, stride_px, cx + 2,  cy - 8, 24, c);
    draw_circle(buf, w, h, stride_px, cx + 26, cy + 8, 16, c);
    draw_rect(buf, w, h, stride_px, cx - 22, cy + 6, 48, 18, c);
}

static void draw_weather_icon(uint16_t *buf, int w, int h, int stride_px,
                              int cx, int cy, weather_kind_t kind, const theme_palette_t *p)
{
    if (kind == W_SUNNY) {
        draw_circle(buf, w, h, stride_px, cx, cy, 24, p->sun);
        /* 8 方向光芒 */
        draw_round_rect(buf, w, h, stride_px, cx - 3, cy - 42, 6, 12, 3, p->sun);
        draw_round_rect(buf, w, h, stride_px, cx - 3, cy + 30, 6, 12, 3, p->sun);
        draw_round_rect(buf, w, h, stride_px, cx - 42, cy - 3, 12, 6, 3, p->sun);
        draw_round_rect(buf, w, h, stride_px, cx + 30, cy - 3, 12, 6, 3, p->sun);
        draw_circle(buf, w, h, stride_px, cx - 26, cy - 26, 4, p->sun);
        draw_circle(buf, w, h, stride_px, cx + 26, cy - 26, 4, p->sun);
        draw_circle(buf, w, h, stride_px, cx - 26, cy + 26, 4, p->sun);
        draw_circle(buf, w, h, stride_px, cx + 26, cy + 26, 4, p->sun);
    } else if (kind == W_PARTLY_CLOUDY) {
        draw_circle(buf, w, h, stride_px, cx + 16, cy - 18, 20, p->sun);
        draw_cloud(buf, w, h, stride_px, cx - 4, cy + 8, p->cloud);
    } else if (kind == W_RAIN) {
        draw_cloud(buf, w, h, stride_px, cx, cy - 10, p->cloud);
        draw_round_rect(buf, w, h, stride_px, cx - 20, cy + 22, 6, 18, 3, p->rain);
        draw_round_rect(buf, w, h, stride_px, cx,      cy + 26, 6, 18, 3, p->rain);
        draw_round_rect(buf, w, h, stride_px, cx + 20, cy + 22, 6, 18, 3, p->rain);
    } else if (kind == W_SNOW) {
        draw_cloud(buf, w, h, stride_px, cx, cy - 10, p->cloud);
        draw_circle(buf, w, h, stride_px, cx - 20, cy + 26, 5, p->snow);
        draw_circle(buf, w, h, stride_px, cx,      cy + 34, 5, p->snow);
        draw_circle(buf, w, h, stride_px, cx + 20, cy + 26, 5, p->snow);
    } else if (kind == W_STORM) {
        draw_cloud(buf, w, h, stride_px, cx, cy - 10, p->cloud);
        draw_round_rect(buf, w, h, stride_px, cx - 6, cy + 16, 14, 8, 2, p->storm);
        draw_round_rect(buf, w, h, stride_px, cx - 10, cy + 22, 12, 8, 2, p->storm);
        draw_round_rect(buf, w, h, stride_px, cx - 4, cy + 28, 8, 14, 2, p->storm);
    } else if (kind == W_FOG) {
        draw_round_rect(buf, w, h, stride_px, cx - 34, cy - 16, 68, 7, 3, p->cloud);
        draw_round_rect(buf, w, h, stride_px, cx - 28, cy,      56, 7, 3, p->cloud);
        draw_round_rect(buf, w, h, stride_px, cx - 34, cy + 16, 68, 7, 3, p->cloud);
    } else {
        /* CLOUDY / UNKNOWN */
        draw_cloud(buf, w, h, stride_px, cx, cy + 4, p->cloud);
    }
}

/* ---- 背光读写 ---- */
static int sysfs_read_int(const char *path, int defval)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return defval;
    int v = defval;
    if (fscanf(fp, "%d", &v) != 1)
        v = defval;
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

    /* 天气缓存 */
    weather_kind_t w_kind;
    char w_temp[16];     /* 例如 "22^C" */
    char w_cond[24];     /* 例如 "SUNNY" */
    char w_hum[16];      /* 例如 "62%" */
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
    if (!cond_raw || !cond_raw[0]) {
        snprintf(short_out, sz, "UNKNOWN");
        return W_UNKNOWN;
    }
    if (strcasestr(cond_raw, "thunder") || strcasestr(cond_raw, "storm")) {
        snprintf(short_out, sz, "STORM");
        return W_STORM;
    }
    if (strcasestr(cond_raw, "snow") || strcasestr(cond_raw, "sleet") || strcasestr(cond_raw, "blizzard")) {
        snprintf(short_out, sz, "SNOW");
        return W_SNOW;
    }
    if (strcasestr(cond_raw, "rain") || strcasestr(cond_raw, "drizzle") || strcasestr(cond_raw, "shower")) {
        snprintf(short_out, sz, "RAIN");
        return W_RAIN;
    }
    if (strcasestr(cond_raw, "fog") || strcasestr(cond_raw, "mist") || strcasestr(cond_raw, "haze")) {
        snprintf(short_out, sz, "FOG");
        return W_FOG;
    }
    if (strcasestr(cond_raw, "partly") || strcasestr(cond_raw, "few")) {
        snprintf(short_out, sz, "PARTLY");
        return W_PARTLY_CLOUDY;
    }
    if (strcasestr(cond_raw, "cloud") || strcasestr(cond_raw, "overcast")) {
        snprintf(short_out, sz, "CLOUDY");
        return W_CLOUDY;
    }
    if (strcasestr(cond_raw, "sun") || strcasestr(cond_raw, "clear")) {
        snprintf(short_out, sz, "SUNNY");
        return W_SUNNY;
    }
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
        PLOG_W("CLOCK", "天气拉取失败 (ret=%d, status=%d, url=%s)", ret, resp.status_code, url);
        http_response_free(&resp);
        return -1;
    }

    char line[128];
    size_t n = resp.body_len < sizeof(line) - 1 ? resp.body_len : sizeof(line) - 1;
    memcpy(line, resp.body, n);
    line[n] = '\0';
    http_response_free(&resp);

    /* 去除尾随换行 */
    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' '))
        line[--n] = '\0';

    char *p1 = strchr(line, '|');
    if (!p1) return -1;
    *p1++ = '\0';
    char *p2 = strchr(p1, '|');
    if (!p2) return -1;
    *p2++ = '\0';

    /* 温度去掉前导 + 号，将 UTF-8 ° 换成 '^'（点阵字库 ° 占位） */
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

    /* 启动先等 8 秒让 Wi-Fi 就绪 */
    sleep(8);
    time_t next_fetch = 0;

    while (g_ic.running) {
        char city[64] = {0};
        ini_cfg_get_weather_city(city, sizeof(city));

        time_t now = time(NULL);
        int city_changed = (strcmp(city, g_ic.last_query_city) != 0);
        if (ini_cfg_get_idle_clock_always_on() && (city_changed || now >= next_fetch)) {
            snprintf(g_ic.last_query_city, sizeof(g_ic.last_query_city), "%s", city);
            if (fetch_weather_once(city) == 0)
                next_fetch = now + WEATHER_REFRESH_SEC;
            else
                next_fetch = now + WEATHER_RETRY_SEC;
        }
        sleep(5);
    }
    return NULL;
}

static void render_idle_screen(fb_dev_t *fb, int is_light, int min_bl)
{
    if (!fb || !fb->map || fb->bpp != 16)
        return;

    uint16_t *base = fb_active_base(fb);
    int w = fb->width;
    int h = fb->height;
    int sp = fb->stride / 2;
    theme_palette_t p = get_palette(is_light);

    /* 背景 */
    draw_rect(base, w, h, sp, 0, 0, w, h, p.bg);

    /* 顶部状态条 */
    draw_round_rect(base, w, h, sp, 140, 42, 200, 36, 18, p.card);
    draw_text_centered(base, w, h, sp, w / 2, 53, "XIAOZHI", 2, p.accent);

    /* 当前时间与日期 */
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    static const char *WDAY[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    char date_str[32];
    snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d  %s",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             (tmv.tm_wday >= 0 && tmv.tm_wday < 7) ? WDAY[tmv.tm_wday] : "");
    draw_text_centered(base, w, h, sp, w / 2, 128, date_str, 3, p.text_secondary);

    /* 大号七段数码管时钟 HH:MM */
    int dw = 84;
    int dh = 156;
    int thick = 16;
    int gap_digit = 16;
    int colon_w = 24;
    int total_w = 4 * dw + 2 * gap_digit + colon_w + 16;
    int sx = (w - total_w) / 2;
    int sy = 195;

    draw_7seg_digit(base, w, h, sp, sx, sy, dw, dh, thick, tmv.tm_hour / 10, p.text_primary, p.seg_dim);
    draw_7seg_digit(base, w, h, sp, sx + dw + gap_digit, sy, dw, dh, thick, tmv.tm_hour % 10, p.text_primary, p.seg_dim);

    int cx_colon = sx + 2 * dw + gap_digit + 8 + colon_w / 2;
    draw_circle(base, w, h, sp, cx_colon, sy + dh / 3, 8, p.accent);
    draw_circle(base, w, h, sp, cx_colon, sy + (2 * dh) / 3, 8, p.accent);

    int rx = sx + 2 * dw + gap_digit + 16 + colon_w;
    draw_7seg_digit(base, w, h, sp, rx, sy, dw, dh, thick, tmv.tm_min / 10, p.text_primary, p.seg_dim);
    draw_7seg_digit(base, w, h, sp, rx + dw + gap_digit, sy, dw, dh, thick, tmv.tm_min % 10, p.text_primary, p.seg_dim);

    /* 分隔线 */
    draw_rect(base, w, h, sp, 64, 405, w - 128, 2, p.border);

    /* 天气卡片 */
    int card_x = 34, card_y = 445, card_w = w - 68, card_h = 230;
    draw_round_rect(base, w, h, sp, card_x, card_y, card_w, card_h, 24, p.border);
    draw_round_rect(base, w, h, sp, card_x + 2, card_y + 2, card_w - 4, card_h - 4, 22, p.card);

    weather_kind_t wk;
    char w_temp[16], w_cond[24], w_hum[16], w_city[48];
    int w_valid;

    pthread_mutex_lock(&g_ic.lock);
    wk = g_ic.w_kind;
    snprintf(w_temp, sizeof(w_temp), "%s", g_ic.w_temp[0] ? g_ic.w_temp : "--");
    snprintf(w_cond, sizeof(w_cond), "%s", g_ic.w_cond[0] ? g_ic.w_cond : "LOADING");
    snprintf(w_hum, sizeof(w_hum), "HUM %s", g_ic.w_hum[0] ? g_ic.w_hum : "--");
    snprintf(w_city, sizeof(w_city), "%s", g_ic.w_city[0] ? g_ic.w_city : "LOCAL");
    w_valid = g_ic.w_valid;
    pthread_mutex_unlock(&g_ic.lock);

    draw_weather_icon(base, w, h, sp, card_x + 92, card_y + card_h / 2, w_valid ? wk : W_PARTLY_CLOUDY, &p);

    int tx = card_x + 178;
    draw_text(base, w, h, sp, tx, card_y + 42, w_temp, 6, p.text_primary);
    draw_text(base, w, h, sp, tx, card_y + 114, w_cond, 3, p.accent);
    draw_text(base, w, h, sp, tx, card_y + 156, w_hum, 2, p.text_secondary);
    draw_text(base, w, h, sp, tx, card_y + 186, w_city, 2, p.text_secondary);

    /* 底部状态信息 */
    char foot[48];
    snprintf(foot, sizeof(foot), "%s  BL %d", is_light ? "LIGHT" : "DARK", min_bl);
    draw_text_centered(base, w, h, sp, w / 2, 735, foot, 2, p.text_secondary);
}

static void *ui_thread_func(void *arg)
{
    (void)arg;
    prctl(PR_SET_NAME, "idle_clock", 0, 0, 0);

    fb_dev_t fb;
    memset(&fb, 0, sizeof(fb));
    fb.fd = -1;

    int last_min = -1;
    int last_light = -1;
    time_t last_draw_ts = 0;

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
                if (cur > min_bl)
                    g_ic.saved_brightness = cur;
                bl_set(min_bl);
                g_ic.dimmed = 1;
                g_ic.force_redraw = 1;
                PLOG_I("CLOCK", "进入待机常显 (saved_bl=%d -> min_bl=%d, theme=%s)",
                       g_ic.saved_brightness, min_bl, is_light ? "light" : "dark");
            }

            if (fb.fd < 0) {
                if (fb_open_dev(&fb) != 0) {
                    PLOG_W("CLOCK", "打开 %s 失败", FB_DEV_PATH);
                    sleep(3);
                    continue;
                }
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
                render_idle_screen(&fb, is_light, min_bl);
            }
        } else {
            if (g_ic.dimmed) {
                int restore = g_ic.saved_brightness > min_bl ? g_ic.saved_brightness : 400;
                bl_set(restore);
                g_ic.dimmed = 0;
                PLOG_I("CLOCK", "退出待机常显，恢复亮度 %d", restore);
            }
            if (fb.fd >= 0) {
                fb_close_dev(&fb);
            }
            last_min = -1;
        }

        sleep(1);
    }

    if (g_ic.dimmed) {
        bl_set(g_ic.saved_brightness > 0 ? g_ic.saved_brightness : 400);
        g_ic.dimmed = 0;
    }
    if (fb.fd >= 0)
        fb_close_dev(&fb);
    return NULL;
}

void idle_clock_start(void)
{
    if (g_ic.running)
        return;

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
    if (active && g_ic.dimmed) {
        int restore = g_ic.saved_brightness > 0 ? g_ic.saved_brightness : 400;
        bl_set(restore);
        g_ic.dimmed = 0;
        PLOG_I("CLOCK", "会话开始，立即恢复亮度 %d", restore);
    } else if (!active) {
        g_ic.force_redraw = 1;
    }
}

void idle_clock_force_redraw(void)
{
    g_ic.force_redraw = 1;
}
