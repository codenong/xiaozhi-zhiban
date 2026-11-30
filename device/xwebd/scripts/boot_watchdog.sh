#!/bin/sh
# boot_watchdog.sh - 基于 sair 进程存活与稳定性检测的看门狗（v3）
# 部署位置: /var/upgrade/boot_watchdog.sh
# 由 /var/upgrade/test.sh 调用 (rcS hook，manager启动sair之前执行)
#
# 工作原理：
#   1. 仅在 /var/upgrade/sair 存在时启动后台守护检测，绝不因人为频繁开关机误删 sair
#   2. 开机等待 15 秒让 manager 拉起 /var/upgrade/sair
#   3. 每 10 秒检查一次 sair 进程是否存在且 PID 稳定未闪退：
#      - 进程存活且 PID 与上次一致：认为正常，未命中计数清零
#      - 进程不存在，或 PID 发生跳变（说明发生闪退被反复拉起）：计数 +1
#   4. 连续 6 次（约 60 秒）均未检测到稳定的 sair 进程，才触发回退到原厂 /usr/bin/sair

RECOVERY_LOG="/var/upgrade/.boot_recovery_log"
SAIR_BIN="/var/upgrade/sair"
SAIR_BACKUP="/var/upgrade/sair_backup"
MARKER="/var/upgrade/.watchdog_triggered"
CHECK_INTERVAL=10
MAX_MISSES=6

log_msg() {
    echo "[BOOT_WATCHDOG] $1" > /dev/ttyprintk 2>/dev/null
}

# 未部署自定义 sair 时无需监控
if [ ! -f "$SAIR_BIN" ]; then
    exit 0
fi

(
    sleep 15
    miss=0
    prev_pid=""

    while true; do
        # 若已被手动删除则退出监控
        if [ ! -f "$SAIR_BIN" ]; then
            exit 0
        fi

        cur_pid=$(pidof sair 2>/dev/null | awk '{print $1}')

        if [ -n "$cur_pid" ]; then
            if [ -z "$prev_pid" ] || [ "$cur_pid" = "$prev_pid" ]; then
                miss=0
            else
                # PID 跳变（可能是崩溃重启，也可能是手动 killall sair 热更）
                miss=$((miss + 1))
                log_msg "sair PID changed ($prev_pid -> $cur_pid), miss=$miss/$MAX_MISSES"
            fi
            prev_pid="$cur_pid"
        else
            miss=$((miss + 1))
            prev_pid=""
            log_msg "sair not running, miss=$miss/$MAX_MISSES"
        fi

        if [ "$miss" -ge "$MAX_MISSES" ]; then
            log_msg "EMERGENCY: sair unstable/missing for $MAX_MISSES checks, rolling back"
            rm -f "$SAIR_BIN" "$SAIR_BACKUP" /var/upgrade/sair_old /var/upgrade/sair_new 2>/dev/null
            rm -rf /dev/shm/sair* 2>/dev/null

            printf '#!/bin/sh\nbusybox telnetd -p 23 -l /bin/sh\nif [ -x /var/upgrade/xwebd ]; then cd /var/upgrade && ./xwebd -d; fi\n/var/upgrade/boot_watchdog.sh\n' > /var/upgrade/test.sh
            chmod 755 /var/upgrade/test.sh

            echo "triggered" > "$MARKER"
            uptime_str=$(cat /proc/uptime 2>/dev/null | awk '{print $1}')
            echo "RECOVERY: process_liveness miss=$miss, uptime=$uptime_str" >> "$RECOVERY_LOG"
            log_msg "Rollback complete, manager will fall back to /usr/bin/sair"
            exit 0
        fi

        sleep "$CHECK_INTERVAL"
    done
) >/dev/null 2>&1 &
