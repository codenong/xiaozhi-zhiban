#ifndef INI_CONFIG_H
#define INI_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

#define XIAOZHI_INI_PATH "/var/upgrade/xiaozhi.ini"

/* 初始化并加载 /var/upgrade/xiaozhi.ini（若不存在则生成带注释的默认模板） */
int ini_config_init(void);

/* 周期检查文件修改时间(st_mtime)，如有变更自动热重载 */
void ini_config_poll_reload(void);

/* 写入/更新指定 section/key 到 xiaozhi.ini 并刷新内存 */
int ini_config_set(const char *section, const char *key, const char *value);

/* [wakeup] */
bool ini_cfg_get_wake_word(char *buf, size_t size);
bool ini_cfg_get_wake_thresh(char *buf, size_t size);
void ini_cfg_get_wakeup_sound(char *buf, size_t size);
int  ini_cfg_get_boot_auto_listen(void);

/* [audio] */
int  ini_cfg_get_listening_mode(void); /* 0=autostop, 1=realtime */
int  ini_cfg_get_aec_mode(void);
int  ini_cfg_get_speak_gate(void);
int  ini_cfg_get_agc_max_gain_q8(void);
int  ini_cfg_get_music_duck_gate(void);
int  ini_cfg_get_music_grace_ms(void);

/* [network] */
bool ini_cfg_get_ws_url(char *buf, size_t size);
bool ini_cfg_get_client_id(char *buf, size_t size);
bool ini_cfg_get_mcp_endpoint(char *buf, size_t size);

/* [display] */
int  ini_cfg_get_idle_clock_always_on(void);
int  ini_cfg_get_idle_clock_min_brightness(void);
void ini_cfg_get_idle_clock_theme(char *buf, size_t size);
void ini_cfg_get_weather_city(char *buf, size_t size);

/* [system] */
int  ini_cfg_get_boot_push_disable(void);
int  ini_cfg_get_rec_dump(void);

#endif
