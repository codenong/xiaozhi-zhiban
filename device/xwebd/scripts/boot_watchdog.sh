#!/bin/sh
# boot_watchdog.sh - 基于 sair 进程存活与稳定性检测的看门狗（v5）
# 部署位置: /var/upgrade/boot_watchdog.sh
# 仅在 sair 确实启动过之后出现闪退/消失才计入异常，避免 manager 延迟拉起误删

RECOVERY_LOG="/var/upgrade/.boot_recovery_log"
SAIR_BIN="/var/upgrade/sair"
SAIR_BACKUP="/var/upgrade/sair_backup"
MARKER="/var/upgrade/.watchdog_triggered"
LOCK_DIR="/tmp/boot_wd.lock"
BOOT_WAIT=20
CHECK_INTERVAL=10
MAX_MISSES=6

log_msg() {
    echo "[BOOT_WATCHDOG] $1" > /dev/ttyprintk 2>/dev/null
}

if [ ! -f "$SAIR_BIN" ]; then
    exit 0
fi

if ! mkdir "$LOCK_DIR" 2>/dev/null; then
    exit 0
fi

(
    trap 'rmdir "$LOCK_DIR" 2>/dev/null' EXIT
    sleep "$BOOT_WAIT"
    seen_sair=0
    miss=0
    prev_pid=""

    while true; do
        if [ ! -f "$SAIR_BIN" ]; then
            exit 0
        fi

        cur_pid=$(pidof sair 2>/dev/null | awk '{print $1}')
        if [ -z "$cur_pid" ]; then
            cur_pid=$(ps 2>/dev/null | awk '/[\/ ]sair( |$)/ && !/awk/ {print $1; exit}')
        fi

        if [ "$seen_sair" -eq 0 ]; then
            if [ -n "$cur_pid" ]; then
                seen_sair=1
                prev_pid="$cur_pid"
                miss=0
            fi
        else
            if [ -n "$cur_pid" ] && [ "$cur_pid" = "$prev_pid" ]; then
                miss=0
            else
                miss=$((miss + 1))
                log_msg "sair unstable ($prev_pid -> ${cur_pid:-dead}), miss=$miss/$MAX_MISSES"
                if [ -n "$cur_pid" ]; then
                    prev_pid="$cur_pid"
                fi
            fi
        fi

        if [ "$miss" -ge "$MAX_MISSES" ]; then
            log_msg "EMERGENCY: sair crash-looping for $MAX_MISSES checks, rolling back"
            ps_snap=$(ps 2>/dev/null | grep -E 'sair|manager' | tr '\n' ';')
            rm -f "$SAIR_BIN" "$SAIR_BACKUP" /var/upgrade/sair_old /var/upgrade/sair_new 2>/dev/null
            rm -rf /dev/shm/sair* 2>/dev/null

            printf '#!/bin/sh\nbusybox telnetd -p 23 -l /bin/sh\nif [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi\n/var/upgrade/boot_watchdog.sh\n' > /var/upgrade/test.sh
            chmod 755 /var/upgrade/test.sh

            echo "triggered" > "$MARKER"
            uptime_str=$(cat /proc/uptime 2>/dev/null | awk '{print $1}')
            echo "RECOVERY: v5 miss=$miss, uptime=$uptime_str, ps=[$ps_snap]" >> "$RECOVERY_LOG"
            log_msg "Rollback complete, manager will fall back to /usr/bin/sair"
            exit 0
        fi

        sleep "$CHECK_INTERVAL"
    done
) >/dev/null 2>&1 &
