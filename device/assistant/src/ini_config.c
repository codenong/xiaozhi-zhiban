#include "ini_config.h"
#include "plog.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    /* [wakeup] */
    char wake_word[128];
    char wake_thresh[32];
    char wakeup_sound[256];
    int  boot_auto_listen;

    /* [audio] */
    int  listening_mode; /* 1=realtime, 0=autostop */
    int  aec_mode;
    int  speak_gate;
    int  agc_max_gain_q8;
    int  music_duck_gate;
    int  music_grace_sec;

    /* [network] */
    char ws_url[256];
    char client_id[128];
    char mcp_endpoint[256];

    /* [display] */
    int  idle_clock_always_on;
    int  idle_clock_min_brightness;
    char idle_clock_theme[16];
    char weather_city[64];

    /* [system] */
    int  boot_push_disable;
    int  rec_dump;
} ini_cfg_data_t;

static pthread_mutex_t g_ini_lock = PTHREAD_MUTEX_INITIALIZER;
static ini_cfg_data_t  g_cfg;
static time_t          g_last_mtime = 0;

static void set_defaults(ini_cfg_data_t *c)
{
    memset(c, 0, sizeof(*c));
    /* [wakeup] */
    snprintf(c->wakeup_sound, sizeof(c->wakeup_sound), "/var/upgrade/wakeup.mp3");
    c->boot_auto_listen = 1;

    /* [audio] */
    c->listening_mode  = 1;     /* realtime */
    c->aec_mode        = 0;
    c->speak_gate      = 600;
    c->agc_max_gain_q8 = 896;   /* 3.50x */
    c->music_duck_gate = 200;
    c->music_grace_sec = 10;

    /* [display] */
    c->idle_clock_always_on      = 1;   /* 默认一直显示 */
    c->idle_clock_min_brightness = 60;  /* 0~900 范围 */
    snprintf(c->idle_clock_theme, sizeof(c->idle_clock_theme), "dark");

    /* [system] */
    c->boot_push_disable = 0;
    c->rec_dump          = 0;
}

static char *trim_ws(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    return s;
}

static void strip_inline_comment(char *s)
{
    bool in_quote = false;
    char qchar = '\0';
    for (int i = 0; s[i]; i++)
    {
        if (!in_quote && (s[i] == '"' || s[i] == '\''))
        {
            in_quote = true;
            qchar = s[i];
        }
        else if (in_quote && s[i] == qchar)
        {
            in_quote = false;
        }
        else if (!in_quote && (s[i] == '#' || s[i] == ';'))
        {
            s[i] = '\0';
            break;
        }
    }
}

static void unquote_str(char *s)
{
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') ||
                     (s[0] == '\'' && s[len - 1] == '\'')))
    {
        s[len - 1] = '\0';
        memmove(s, s + 1, len - 1);
    }
}

static int parse_bool_int(const char *val, int def)
{
    if (!val || !val[0]) return def;
    if (strcasecmp(val, "1") == 0 || strcasecmp(val, "true") == 0 ||
        strcasecmp(val, "yes") == 0 || strcasecmp(val, "on") == 0)
        return 1;
    if (strcasecmp(val, "0") == 0 || strcasecmp(val, "false") == 0 ||
        strcasecmp(val, "no") == 0 || strcasecmp(val, "off") == 0)
        return 0;
    return def;
}

static void apply_kv(ini_cfg_data_t *c, const char *sec, const char *key, const char *val)
{
    if (strcmp(sec, "wakeup") == 0)
    {
        if (strcmp(key, "wake_word") == 0)
            snprintf(c->wake_word, sizeof(c->wake_word), "%s", val);
        else if (strcmp(key, "wake_thresh") == 0)
            snprintf(c->wake_thresh, sizeof(c->wake_thresh), "%s", val);
        else if (strcmp(key, "wakeup_sound") == 0 && val[0])
            snprintf(c->wakeup_sound, sizeof(c->wakeup_sound), "%s", val);
        else if (strcmp(key, "boot_auto_listen") == 0)
            c->boot_auto_listen = parse_bool_int(val, c->boot_auto_listen);
    }
    else if (strcmp(sec, "audio") == 0)
    {
        if (strcmp(key, "listening_mode") == 0)
        {
            if (strcasecmp(val, "auto") == 0 || strcasecmp(val, "autostop") == 0 || strcmp(val, "0") == 0)
                c->listening_mode = 0;
            else if (strcasecmp(val, "realtime") == 0 || strcmp(val, "1") == 0)
                c->listening_mode = 1;
        }
        else if (strcmp(key, "aec_mode") == 0)
            c->aec_mode = parse_bool_int(val, c->aec_mode);
        else if (strcmp(key, "speak_gate") == 0 && val[0])
        {
            int v = atoi(val);
            if (v >= 0) c->speak_gate = v;
        }
        else if (strcmp(key, "agc_max_gain") == 0 && val[0])
        {
            double g = atof(val);
            if (g >= 1.0 && g <= 6.0)
                c->agc_max_gain_q8 = (int)(g * 256.0 + 0.5);
        }
        else if (strcmp(key, "music_duck_gate") == 0 && val[0])
        {
            int v = atoi(val);
            if (v >= 0) c->music_duck_gate = v;
        }
        else if (strcmp(key, "music_grace_sec") == 0 && val[0])
        {
            int v = atoi(val);
            if (v >= 0 && v <= 60) c->music_grace_sec = v;
        }
    }
    else if (strcmp(sec, "network") == 0)
    {
        if (strcmp(key, "ws_url") == 0)
            snprintf(c->ws_url, sizeof(c->ws_url), "%s", val);
        else if (strcmp(key, "client_id") == 0)
            snprintf(c->client_id, sizeof(c->client_id), "%s", val);
        else if (strcmp(key, "mcp_endpoint") == 0)
            snprintf(c->mcp_endpoint, sizeof(c->mcp_endpoint), "%s", val);
    }
    else if (strcmp(sec, "display") == 0)
    {
        if (strcmp(key, "idle_clock_always_on") == 0)
            c->idle_clock_always_on = parse_bool_int(val, c->idle_clock_always_on);
        else if (strcmp(key, "idle_clock_min_brightness") == 0 && val[0])
        {
            int v = atoi(val);
            if (v >= 1 && v <= 900) c->idle_clock_min_brightness = v;
        }
        else if (strcmp(key, "idle_clock_theme") == 0 && val[0])
        {
            if (strcasecmp(val, "light") == 0 || strcasecmp(val, "dark") == 0)
                snprintf(c->idle_clock_theme, sizeof(c->idle_clock_theme), "%s",
                         strcasecmp(val, "light") == 0 ? "light" : "dark");
        }
        else if (strcmp(key, "weather_city") == 0)
            snprintf(c->weather_city, sizeof(c->weather_city), "%s", val);
    }
    else if (strcmp(sec, "system") == 0)
    {
        if (strcmp(key, "boot_push_disable") == 0)
            c->boot_push_disable = parse_bool_int(val, c->boot_push_disable);
        else if (strcmp(key, "rec_dump") == 0)
            c->rec_dump = parse_bool_int(val, c->rec_dump);
    }
}

static int load_ini_file_locked(void)
{
    ini_cfg_data_t tmp;
    set_defaults(&tmp);

    FILE *fp = fopen(XIAOZHI_INI_PATH, "r");
    if (!fp)
        return -1;

    char line[512];
    char section[64] = "";
    while (fgets(line, sizeof(line), fp))
    {
        char *p = trim_ws(line);
        if (!p[0] || p[0] == '#' || p[0] == ';')
            continue;

        if (p[0] == '[')
        {
            char *end = strchr(p, ']');
            if (end)
            {
                *end = '\0';
                char *sec = trim_ws(p + 1);
                for (int i = 0; sec[i]; i++)
                    sec[i] = (char)tolower((unsigned char)sec[i]);
                snprintf(section, sizeof(section), "%s", sec);
            }
            continue;
        }

        strip_inline_comment(p);
        char *eq = strchr(p, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = trim_ws(p);
        char *val = trim_ws(eq + 1);
        unquote_str(val);
        for (int i = 0; key[i]; i++)
            key[i] = (char)tolower((unsigned char)key[i]);

        if (key[0])
            apply_kv(&tmp, section, key, val);
    }
    fclose(fp);

    g_cfg = tmp;
    return 0;
}

static void write_default_ini(void)
{
    FILE *fp = fopen(XIAOZHI_INI_PATH, "w");
    if (!fp)
        return;
    fprintf(fp,
            "# 智伴 1X (xiaozhi-zhiban) 统一配置文件\n"
            "# 规则: 支持 # 或 ; 注释；缺省项自动使用代码默认值\n"
            "\n"
            "[wakeup]\n"
            "# 自定义唤醒词拼音(空格分隔)，留空使用原厂默认(zhi ban zhi ban)，重启生效\n"
            "wake_word =\n"
            "# 唤醒灵敏度阈值(越小越灵敏，常用 0.12~0.25)，留空使用默认，重启生效\n"
            "wake_thresh =\n"
            "# 自定义本地唤醒提示音路径(不存在则自动回退内置双音提示音)，热生效\n"
            "wakeup_sound = /var/upgrade/wakeup.mp3\n"
            "# 开机就绪后是否自动开启监听 (1=开启, 0=等待唤醒词)，重启生效\n"
            "boot_auto_listen = 1\n"
            "\n"
            "[audio]\n"
            "# 对话监听模式: realtime(连续对话) 或 auto(单轮)，重启生效\n"
            "listening_mode = realtime\n"
            "# 云端 AEC 标记 (0=关闭/使用本地FFVP, 1=开启)，重启生效\n"
            "aec_mode = 0\n"
            "# Speaking(播报/讲故事)期间近场防打断门限 (0=关闭, 默认600)，热生效\n"
            "speak_gate = 600\n"
            "# 安静环境自适应 AGC 最大放大倍数 (1.0~6.0, 默认3.5)，热生效\n"
            "agc_max_gain = 3.5\n"
            "# 放歌期间人声自动闪避基础门限 (0=关闭, 默认200)，热生效\n"
            "music_duck_gate = 200\n"
            "# 放歌起播后保持开麦监听秒数 (0~60, 默认10)，热生效\n"
            "music_grace_sec = 10\n"
            "\n"
            "[network]\n"
            "# 留空则使用设备激活/OTA默认配置，重启生效\n"
            "ws_url =\n"
            "client_id =\n"
            "mcp_endpoint =\n"
            "\n"
            "[display]\n"
            "# 待机是否一直显示时间与天气 (1=常显并降到最小亮度, 0=关闭)，热生效\n"
            "idle_clock_always_on = 1\n"
            "# 待机界面主题 (dark=深色, light=亮色; 默认 dark)，热生效\n"
            "idle_clock_theme = dark\n"
            "# 待机常显最小背光亮度 (1~900, 默认60)，热生效\n"
            "idle_clock_min_brightness = 60\n"
            "# 天气城市名 (留空自动按 IP 定位, 例如 Beijing/Shanghai)，热生效\n"
            "weather_city =\n"
            "\n"
            "[system]\n"
            "# 抑制原厂开机广告推送 (0=不抑制, 1=抑制)，重启生效\n"
            "boot_push_disable = 0\n"
            "# 上行与FFVP诊断开关 (0=关闭, 1=开启)，热生效\n"
            "rec_dump = 0\n");
    fclose(fp);
}

int ini_config_init(void)
{
    pthread_mutex_lock(&g_ini_lock);
    set_defaults(&g_cfg);

    struct stat st;
    if (stat(XIAOZHI_INI_PATH, &st) != 0)
    {
        write_default_ini();
        if (stat(XIAOZHI_INI_PATH, &st) == 0)
            g_last_mtime = st.st_mtime;
        PLOG_I("CFG", "已生成默认配置文件: %s", XIAOZHI_INI_PATH);
        pthread_mutex_unlock(&g_ini_lock);
        return 0;
    }

    g_last_mtime = st.st_mtime;
    int ret = load_ini_file_locked();
    pthread_mutex_unlock(&g_ini_lock);
    PLOG_I("CFG", "已加载 %s (ret=%d, speak_gate=%d, agc_max=%.2fx, duck_gate=%d)",
           XIAOZHI_INI_PATH, ret, g_cfg.speak_gate,
           g_cfg.agc_max_gain_q8 / 256.0, g_cfg.music_duck_gate);
    return ret;
}

void ini_config_poll_reload(void)
{
    struct stat st;
    if (stat(XIAOZHI_INI_PATH, &st) != 0)
        return;

    pthread_mutex_lock(&g_ini_lock);
    if (st.st_mtime != g_last_mtime)
    {
        g_last_mtime = st.st_mtime;
        if (load_ini_file_locked() == 0)
        {
            PLOG_I("CFG", "xiaozhi.ini 已热重载 (speak_gate=%d, agc_max=%.2fx, duck_gate=%d, rec_dump=%d)",
                   g_cfg.speak_gate, g_cfg.agc_max_gain_q8 / 256.0,
                   g_cfg.music_duck_gate, g_cfg.rec_dump);
        }
    }
    pthread_mutex_unlock(&g_ini_lock);
}

int ini_config_set(const char *section, const char *key, const char *value)
{
    if (!section || !key || !value)
        return -1;

    pthread_mutex_lock(&g_ini_lock);
    if (access(XIAOZHI_INI_PATH, F_OK) != 0)
        write_default_ini();

    FILE *fp = fopen(XIAOZHI_INI_PATH, "r");
    if (!fp)
    {
        pthread_mutex_unlock(&g_ini_lock);
        return -1;
    }

    char tmp_path[128];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", XIAOZHI_INI_PATH);
    FILE *out = fopen(tmp_path, "w");
    if (!out)
    {
        fclose(fp);
        pthread_mutex_unlock(&g_ini_lock);
        return -1;
    }

    char line[512];
    char cur_sec[64] = "";
    bool updated = false;
    bool in_target_sec = false;

    while (fgets(line, sizeof(line), fp))
    {
        char copy[512];
        snprintf(copy, sizeof(copy), "%s", line);
        char *p = trim_ws(copy);

        if (p[0] == '[')
        {
            if (in_target_sec && !updated)
            {
                fprintf(out, "%s = %s\n", key, value);
                updated = true;
            }
            char *end = strchr(p, ']');
            if (end)
            {
                *end = '\0';
                char *sec = trim_ws(p + 1);
                snprintf(cur_sec, sizeof(cur_sec), "%s", sec);
                in_target_sec = (strcasecmp(cur_sec, section) == 0);
            }
            fputs(line, out);
            continue;
        }

        if (in_target_sec && p[0] && p[0] != '#' && p[0] != ';')
        {
            char *eq = strchr(p, '=');
            if (eq)
            {
                *eq = '\0';
                char *k = trim_ws(p);
                if (strcasecmp(k, key) == 0)
                {
                    fprintf(out, "%s = %s\n", key, value);
                    updated = true;
                    continue;
                }
            }
        }
        fputs(line, out);
    }

    if (!updated)
    {
        if (!in_target_sec)
            fprintf(out, "\n[%s]\n", section);
        fprintf(out, "%s = %s\n", key, value);
    }

    fclose(fp);
    fclose(out);
    unlink(XIAOZHI_INI_PATH);
    rename(tmp_path, XIAOZHI_INI_PATH);

    struct stat st;
    if (stat(XIAOZHI_INI_PATH, &st) == 0)
        g_last_mtime = st.st_mtime;
    load_ini_file_locked();
    pthread_mutex_unlock(&g_ini_lock);
    return 0;
}

bool ini_cfg_get_wake_word(char *buf, size_t size)
{
    pthread_mutex_lock(&g_ini_lock);
    bool ok = (g_cfg.wake_word[0] != '\0');
    if (ok && buf && size > 0)
        snprintf(buf, size, "%s", g_cfg.wake_word);
    pthread_mutex_unlock(&g_ini_lock);
    return ok;
}

bool ini_cfg_get_wake_thresh(char *buf, size_t size)
{
    pthread_mutex_lock(&g_ini_lock);
    bool ok = (g_cfg.wake_thresh[0] != '\0');
    if (ok && buf && size > 0)
        snprintf(buf, size, "%s", g_cfg.wake_thresh);
    pthread_mutex_unlock(&g_ini_lock);
    return ok;
}

void ini_cfg_get_wakeup_sound(char *buf, size_t size)
{
    if (!buf || size == 0) return;
    pthread_mutex_lock(&g_ini_lock);
    snprintf(buf, size, "%s", g_cfg.wakeup_sound);
    pthread_mutex_unlock(&g_ini_lock);
}

int ini_cfg_get_boot_auto_listen(void)
{
    return g_cfg.boot_auto_listen;
}

int ini_cfg_get_listening_mode(void)
{
    return g_cfg.listening_mode;
}

int ini_cfg_get_aec_mode(void)
{
    return g_cfg.aec_mode;
}

int ini_cfg_get_speak_gate(void)
{
    return g_cfg.speak_gate;
}

int ini_cfg_get_agc_max_gain_q8(void)
{
    return g_cfg.agc_max_gain_q8;
}

int ini_cfg_get_music_duck_gate(void)
{
    return g_cfg.music_duck_gate;
}

int ini_cfg_get_music_grace_ms(void)
{
    return g_cfg.music_grace_sec * 1000;
}

bool ini_cfg_get_ws_url(char *buf, size_t size)
{
    pthread_mutex_lock(&g_ini_lock);
    bool ok = (g_cfg.ws_url[0] != '\0');
    if (ok && buf && size > 0)
        snprintf(buf, size, "%s", g_cfg.ws_url);
    pthread_mutex_unlock(&g_ini_lock);
    return ok;
}

bool ini_cfg_get_client_id(char *buf, size_t size)
{
    pthread_mutex_lock(&g_ini_lock);
    bool ok = (g_cfg.client_id[0] != '\0');
    if (ok && buf && size > 0)
        snprintf(buf, size, "%s", g_cfg.client_id);
    pthread_mutex_unlock(&g_ini_lock);
    return ok;
}

bool ini_cfg_get_mcp_endpoint(char *buf, size_t size)
{
    pthread_mutex_lock(&g_ini_lock);
    bool ok = (g_cfg.mcp_endpoint[0] != '\0');
    if (ok && buf && size > 0)
        snprintf(buf, size, "%s", g_cfg.mcp_endpoint);
    pthread_mutex_unlock(&g_ini_lock);
    return ok;
}

int ini_cfg_get_boot_push_disable(void)
{
    return g_cfg.boot_push_disable;
}

int ini_cfg_get_idle_clock_always_on(void)
{
    return g_cfg.idle_clock_always_on;
}

int ini_cfg_get_idle_clock_min_brightness(void)
{
    return g_cfg.idle_clock_min_brightness;
}

void ini_cfg_get_idle_clock_theme(char *buf, size_t size)
{
    if (!buf || size == 0) return;
    pthread_mutex_lock(&g_ini_lock);
    snprintf(buf, size, "%s", g_cfg.idle_clock_theme[0] ? g_cfg.idle_clock_theme : "dark");
    pthread_mutex_unlock(&g_ini_lock);
}

void ini_cfg_get_weather_city(char *buf, size_t size)
{
    if (!buf || size == 0) return;
    pthread_mutex_lock(&g_ini_lock);
    snprintf(buf, size, "%s", g_cfg.weather_city);
    pthread_mutex_unlock(&g_ini_lock);
}

int ini_cfg_get_rec_dump(void)
{
    return g_cfg.rec_dump;
}
