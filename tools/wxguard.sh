#!/system/bin/sh
# 知言 · 微信常驻看守（wxguard）
#
# 目标：让微信（com.tencent.mm）在一台已 root 的 Android 上尽可能不被冻结、不被断网、
# 不被回收；异常死亡能自动恢复；同时用户随时可以明确停止保活并正常关闭微信。
#
# 设计原则：
#   1. 只用系统与 KernelSU/ReSukiSU 的原生能力。以 /system/bin/sh 运行，工具取 /system/bin
#      （toybox），不依赖 Termux、LSPosed、Zygisk。
#   2. 尽量不改系统全局行为：Doze 只加白名单（不动 deviceidle 全局开关）、不碰全局 LMK、
#      不长期强占 oom_score_adj、不用永久亮屏。
#   2b. 「关掉整个 Doze」是另一件事，不在本脚本范围。
#   3. 保活与用户主动停止用持久化的 ARMED / PAUSED 区分。绝不无条件拉起：只有 ARMED 且判定为
#      「崩溃或被系统回收」才恢复；PAUSED 一律不碰微信；用户在系统里手动强停（stopped=true）
#      默认被尊重并转入 PAUSED。
#   4. 只冻结不死：被冻住只写 freezer cgroup 解冻（有冷却），不因为冻结就强杀重启。
#      解冻由 cgroup.events 的 inotify 事件驱动（冻住后几毫秒内解冻），每 5 秒的轮询只是兜底。
#   5. 重启有冷却、每小时预算、指数退避与连续崩溃保护，避免无限快速重启把账号送进风控。
#   6. 低功耗：默认 30 秒一轮，只在小睡分片之间检查状态，状态不变不写日志。
#
# 命令：
#   wxguard start|arm        进入 ARMED：应用系统配置并启动 watchdog（开机由 service.sh 调 boot）
#   wxguard stop|pause       进入 PAUSED：先暂停 watchdog，再允许你正常关闭微信（不杀微信）
#   wxguard kill             进入 PAUSED 并强停微信（停止保活并关闭微信）
#   wxguard restart          重启 watchdog（保持当前 ARMED/PAUSED）
#   wxguard toggle           在 ARMED / PAUSED 之间切换（KernelSU 模块 action 按钮用）
#   wxguard status [--json]  打印当前状态
#   wxguard apply            只应用 Doze/AppOps/网络/待机桶配置
#   wxguard once|check       只跑一轮探针，不动微信（排查用）
#   wxguard log [N]          看最近 N 行日志
#   wxguard run              watchdog 主循环（内部使用）
#   wxguard thaw-watch PID   冻结事件监听（内部使用，由 run 拉起，PID 是 watchdog 的）
#   wxguard boot             开机恢复上次状态（service.sh 调用）
#
# 环境变量（也可写进 $DIR/guard.conf，脚本会 source；环境变量优先）：
#   WXGUARD_INTERVAL、WXGUARD_MIN_GAP、WXGUARD_MAX_RESTARTS、WXGUARD_CRASH_LIMIT、
#   WXGUARD_CRASH_WINDOW、WXGUARD_BACKOFF_BASE/MAX、WXGUARD_GRACE、WXGUARD_RESPECT_FORCE_STOP、
#   WXGUARD_THAW_COOLDOWN、WXGUARD_OEM=1 时额外尝试厂商 AppOps、
#   WXGUARD_FRESH_MODE=ARMED|PAUSED 只决定「没有任何 guard.state 时的初始模式」。
set -u
export PATH=/system/bin:/system/xbin:/data/adb/ksu/bin:/data/adb/magisk:${PATH:-}

SELF=$(readlink -f "$0" 2>/dev/null || echo "$0")

# ---- 路径与默认值 ---------------------------------------------------------
DIR=${WXGUARD_DIR:-/data/adb/satori-wx}
CONF=${WXGUARD_CONF:-$DIR/guard.conf}
# shellcheck source=/dev/null
[ -r "$CONF" ] && . "$CONF"

PKG=${WXGUARD_PKG:-com.tencent.mm}
PORT=${WXGUARD_PORT:-5601}
TOKEN=${WXGUARD_TOKEN:-}
INTERVAL=${WXGUARD_INTERVAL:-30}
MIN_GAP=${WXGUARD_MIN_GAP:-120}
MAX_RESTARTS=${WXGUARD_MAX_RESTARTS:-4}
RESTART_WINDOW=${WXGUARD_RESTART_WINDOW:-3600}
CRASH_LIMIT=${WXGUARD_CRASH_LIMIT:-3}
CRASH_WINDOW=${WXGUARD_CRASH_WINDOW:-600}
BACKOFF_BASE=${WXGUARD_BACKOFF_BASE:-60}
BACKOFF_MAX=${WXGUARD_BACKOFF_MAX:-900}
STABLE_WINDOW=${WXGUARD_STABLE_WINDOW:-600}
GRACE=${WXGUARD_GRACE:-180}
RECOVER_WAIT=${WXGUARD_RECOVER_WAIT:-60}
UNRESPONSIVE_LIMIT=${WXGUARD_UNRESPONSIVE_LIMIT:-6}
THAW_COOLDOWN=${WXGUARD_THAW_COOLDOWN:-5}
OFFLINE_LIMIT=${WXGUARD_OFFLINE_LIMIT:-10}
OFFLINE_RESTART_WINDOW=${WXGUARD_OFFLINE_RESTART_WINDOW:-1800}
RESPECT_FORCE_STOP=${WXGUARD_RESPECT_FORCE_STOP:-1}
FRESH_MODE=${WXGUARD_FRESH_MODE:-ARMED}
OEM=${WXGUARD_OEM:-0}
PING_HOST=${WXGUARD_PING_HOST:-223.5.5.5}
MAX_LOG_BYTES=${WXGUARD_MAX_LOG_BYTES:-2000000}
# 启动与故障退避使用系统 sleep，常态分片在 shell 内等待。
SLEEP=${WXGUARD_SLEEP:-/system/bin/sleep}

CGROUP_APPS=${WXGUARD_CGROUP_APPS:-/sys/fs/cgroup/apps}
STATE=$DIR/guard.state
PIDFILE=$DIR/guard.pid
WATCHPID=$DIR/guard.thaw.pid
LOG=$DIR/guard.log
RESTARTS=$DIR/guard.restarts
LOCKDIR=$DIR/guard.lock
VERSION=2
umask 077

# ---- 基础工具 -------------------------------------------------------------
log() {
    mkdir -p "$DIR" 2>/dev/null
    printf '%s %s\n' "$(date '+%F %T')" "$*" >> "$LOG" 2>/dev/null
    chmod 0600 "$LOG" 2>/dev/null
    local size
    size=$(stat -c %s "$LOG" 2>/dev/null || echo 0)
    if [ "$size" -gt "$MAX_LOG_BYTES" ]; then
        tail -n 400 "$LOG" > "$LOG.tmp" 2>/dev/null && mv "$LOG.tmp" "$LOG"
    fi
}

# mksh 在无数据的私有管道上等定时器，打开后即解除文件名。
# 不支持 FIFO 或内建超时时保留系统 sleep，避免出错空转。
prepare_wait() {
    local pipe=$DIR/.timer.$$
    [ -n "${KSH_VERSION:-}" ] && [ "$SLEEP" = /system/bin/sleep ] || return 0
    mkfifo -m 600 "$pipe" 2>/dev/null || return 0
    exec 8<> "$pipe"
    rm -f "$pipe"
    timer_ready=1
}

wait_slice() {
    local before=$SECONDS
    if [ "${timer_ready:-0}" = 1 ]; then
        read -r -t "$1" _ <&8 || :
        [ $((SECONDS - before)) -ge $(($1 - 1)) ] && [ "$SECONDS" != "$before" ] && return 0
        timer_ready=0
    fi
    "$SLEEP" "$1" 2>/dev/null
}

nap() {
    local left=$1 step
    while [ "$left" -gt 0 ]; do
        step=5
        [ "$left" -lt "$step" ] && step=$left
        wait_slice "$step" || return 1
        armed || return 1
        fast_thaw
        left=$((left - step))
    done
}

now() { if [ -n "${EPOCHREALTIME:-}" ]; then echo "${EPOCHREALTIME%.*}"; else date +%s; fi; }
is_num() { case "${1:-}" in ''|*[!0-9]*) return 1 ;; *) return 0 ;; esac; }

lock() {
    local n=0
    while ! mkdir "$LOCKDIR" 2>/dev/null; do
        n=$((n + 1))
        if [ "$n" -ge 40 ]; then
            rmdir "$LOCKDIR" 2>/dev/null
            mkdir "$LOCKDIR" 2>/dev/null && break
        fi
        "$SLEEP" 0.25 2>/dev/null || "$SLEEP" 1 2>/dev/null
    done
}
unlock() { rmdir "$LOCKDIR" 2>/dev/null; }

# ---- 持久化状态 -----------------------------------------------------------
mkdir -p "$DIR" 2>/dev/null
chmod 0700 "$DIR" 2>/dev/null

state_get() {
    local key value
    [ -r "$STATE" ] || return 0
    while IFS='=' read -r key value; do
        if [ "$key" = "$1" ]; then echo "$value"; return 0; fi
    done < "$STATE"
    return 0
}

armed() {
    local line
    while IFS= read -r line; do
        case $line in MODE=ARMED) return 0 ;; MODE=*) return 1 ;; esac
    done < "$STATE"
    return 1
}

state_set() {
    local tmp="$STATE.$$.tmp" line
    [ -f "$STATE" ] || : > "$STATE"
    {
        while IFS= read -r line; do
            case "$line" in "$1="*) ;; *) echo "$line" ;; esac
        done < "$STATE"
        echo "$1=$2"
    } > "$tmp" && mv -f "$tmp" "$STATE"
}

# 内存保留每次成功的时刻。首次上线、掉线和每五分钟才更新持久化快照。
# 更新与用户暂停串行，避免旧的 ARMED 覆盖 PAUSED。
note_online() {
    local ts
    if [ "$1" = true ]; then
        ts=${EPOCHREALTIME:-}
        ts=${ts%.*}
        [ -n "$ts" ] || ts=$(now)
        last_good=$ts
        if [ "$ts" -ge "${last_saved:-0}" ] && [ $((ts - ${last_saved:-0})) -lt 300 ]; then return 0; fi
    else
        [ "${last_good:-0}" -gt 0 ] && [ "$last_good" != "${last_saved:-0}" ] || return 0
    fi
    lock
    if armed && state_set LAST_ONLINE "$last_good"; then last_saved=$last_good; fi
    unlock
}

state_init() {
    [ -s "$STATE" ] && return 0
    # A brand-new install starts ARMED. The module exists to serve a loopback Satori API,
    # and Android/ColorOS freeze WeChat's uid within minutes of the screen going off; with
    # the guard paused the TCP port stays open (the kernel still completes the handshake)
    # while nothing ever answers, so clients hang instead of seeing an error. Defaulting to
    # PAUSED made a fresh install look healthy and silently stop working. Set
    # WXGUARD_FRESH_MODE=PAUSED in guard.conf to opt out.
    local mode=$FRESH_MODE
    case "$mode" in ARMED|PAUSED) ;; *) mode=ARMED ;; esac
    : > "$STATE"
    state_set MODE "$mode"
    state_set REASON fresh-install
    state_set SINCE "$(now)"
    state_set ARMS 0
    state_set PAUSES 0
    state_set CONSEC_FAIL 0
    state_set LAST_RESTART 0
    state_set LAST_ONLINE 0
}

num() { local v; v=$(state_get "$1"); is_num "$v" || v=0; echo "$v"; }
cur_mode() { local m; m=$(state_get MODE); [ -z "$m" ] && m=PAUSED; echo "$m"; }

set_mode() {  # set_mode ARMED|PAUSED <reason>
    state_set MODE "$1"
    state_set REASON "$2"
    state_set SINCE "$(now)"
    if [ "$1" = "ARMED" ]; then
        state_set ARMS "$(( $(num ARMS) + 1 ))"
    else
        state_set PAUSES "$(( $(num PAUSES) + 1 ))"
    fi
}

daemon_pid() {
    local p
    read -r p 2>/dev/null < "$PIDFILE" && is_num "$p" && [ "$p" -gt 1 ] && echo "$p"
}

# PID 在重启后可能被分给别的进程。只接受同一守护脚本的对应子命令。
guard_process() {
    local p=$1 cmd path action
    is_num "$p" && [ "$p" -gt 1 ] || return 1
    {
        IFS= read -r -d '' cmd && IFS= read -r -d '' path && IFS= read -r -d '' action
    } 2>/dev/null < "/proc/$p/cmdline" || return 1
    [ "${cmd##*/}" = sh ] && [ "$path" = "$SELF" ] && [ "$action" = "$2" ]
}

daemon_running() { guard_process "$(daemon_pid)" run; }

# ---- 微信进程与系统状态 ----------------------------------------------------
wx_main_pids() { pgrep -f "^$PKG$" 2>/dev/null; }
wx_any_pids()  { pgrep -f "^$PKG" 2>/dev/null; }
wx_uid() { stat -c %u "/data/data/$PKG" 2>/dev/null; }

# 用户手动「强行停止」会把 package 的 stopped 置位；系统自己回收（LMK/冻死）不会。
wx_user_stopped() {
    dumpsys package "$PKG" 2>/dev/null | grep -m1 "[[:space:]]User 0: " | grep -q "stopped=true"
}

device_online() {
    ping -c 1 -W 3 "$PING_HOST" >/dev/null 2>&1 && return 0
    ping -c 1 -w 3 "$PING_HOST" >/dev/null 2>&1
}

# 被冻住的判据：AOSP 按 pid 冻（pid_*/cgroup.freeze=1），ColorOS 的 OplusHansManager 按 uid 冻
# （uid_*/cgroup.freeze=1）；wchan=do_freezer_trap 是最后一道旁证。
frozen_now() {
    local uid=$1 v d
    is_num "$uid" || return 1
    for d in "$CGROUP_APPS/uid_$uid" "$CGROUP_APPS/uid_$uid"/pid_*; do
        [ -r "$d/cgroup.freeze" ] || continue
        read -r v 2>/dev/null < "$d/cgroup.freeze"
        [ "$v" = 1 ] && return 0
    done
    return 1
}

wx_frozen() {
    local v=""
    frozen_now "$2" && return 0
    [ -n "$1" ] || return 1
    read -r v 2>/dev/null < "/proc/$1/wchan"
    [ "$v" = do_freezer_trap ]
}

# 用完整的 argv[0] 复核进程，只有宿主更替才重查进程表与 UID。
refresh_host() {
    local name
    if [ -n "${host_pid:-}" ] && IFS= read -r -d '' name 2>/dev/null < "/proc/$host_pid/cmdline" &&
            [ "$name" = "$PKG" ] && [ -n "${host_uid:-}" ]; then return 0; fi
    host_pid=$(wx_main_pids | head -1)
    host_uid=$(wx_uid)
}

# 精确解冻：写 微信 自己的 freezer cgroup 置 0。不拉起、不重启、不动前台、不打断用户。
thaw_wx() {  # thaw_wx <uid> <为什么>
    local uid=$1 why=$2 d n=0
    case "$uid" in ''|*[!0-9]*) uid="" ;; esac
    log "thaw: 微信被冻住（$why），写 freezer cgroup 解冻"
    if [ -n "$uid" ]; then
        if [ -w "$CGROUP_APPS/uid_$uid/cgroup.freeze" ]; then
            printf 0 > "$CGROUP_APPS/uid_$uid/cgroup.freeze" 2>/dev/null && n=$((n + 1))
        fi
        for d in "$CGROUP_APPS/uid_$uid"/pid_*; do
            [ -w "$d/cgroup.freeze" ] || continue
            printf 0 > "$d/cgroup.freeze" 2>/dev/null && n=$((n + 1))
        done
    fi
    [ "$n" -eq 0 ] && log "thaw: 一个 freezer cgroup 都没写成（uid=${uid:-?}，路径 $CGROUP_APPS）"
    return 0
}

# 30 秒健康检查之间每 5 秒读一次 微信 的冻结状态。
fast_thaw() {
    local uid=${host_uid:-}
    [ -n "$uid" ] || uid=$(wx_uid)
    frozen_now "$uid" && armed || return 0
    [ $(( $(now) - ${last_thaw:-0} )) -ge "$THAW_COOLDOWN" ] || return 0
    last_thaw=$(now)
    thaw_wx "$uid" "fast cgroup check"
}

# ---- 冻结事件驱动的即时解冻 --------------------------------------------------
# OplusHansManager 隔几秒就按 uid 冻一次微信。上面的 fast_thaw 每 5 秒才看一眼 cgroup，
# 一次冻结最长要卡 5–10 秒：这段时间回环端口还能握手、却没人应答，客户端看到的就是
# 「指令发出去很久才有回复」。cgroup.events 里 frozen 一变就有 inotify 事件（真机实测冻结后
# 6ms 内到），所以直接监听它，事件一到就解冻，微信实际停摆只有几毫秒。轮询保留作兜底。
thaw_now() {  # thaw_now <uid>：只把冻着的写回 0
    local uid=$1 v d
    read -r v 2>/dev/null < "$CGROUP_APPS/uid_$uid/cgroup.freeze" && [ "$v" = "1" ] \
        && echo 0 2>/dev/null > "$CGROUP_APPS/uid_$uid/cgroup.freeze"
    for d in "$CGROUP_APPS/uid_$uid"/pid_*; do
        read -r v 2>/dev/null < "$d/cgroup.freeze" && [ "$v" = "1" ] && echo 0 2>/dev/null > "$d/cgroup.freeze"
    done
    return 0
}

# 监听独立于可能被 HTTP 阻塞的主循环。只在 cgroup 列表变化或监听进程退出时换订阅。
thaw_watch() {
    local parent=$1 uid files f current='' listener='' pipe=$DIR/.events.$$
    local n=0 last_log=$SECONDS win=$SECONDS burst=0 refresh=0
    command -v inotifyd >/dev/null || return 1
    mkfifo -m 600 "$pipe" || return 1
    exec 7<> "$pipe"
    rm -f "$pipe"
    trap 'exit 0' TERM INT HUP
    trap '[ -z "$listener" ] || kill "$listener" 2>/dev/null' EXIT
    uid=$(wx_uid)
    while kill -0 "$parent" 2>/dev/null; do
        [ -n "$uid" ] && [ -d "$CGROUP_APPS/uid_$uid" ] || uid=$(wx_uid)
        files=""
        if is_num "$uid"; then
            for f in "$CGROUP_APPS/uid_$uid/cgroup.events" "$CGROUP_APPS/uid_$uid"/pid_*/cgroup.events; do
                [ -r "$f" ] && files="$files $f:c"
            done
        fi
        if [ "$files" != "$current" ] || [ -z "$listener" ] || ! kill -0 "$listener" 2>/dev/null; then
            if [ -n "$listener" ]; then
                kill "$listener" 2>/dev/null
                wait "$listener" 2>/dev/null
                listener=''
            fi
            if [ -z "$files" ]; then "$SLEEP" 5; continue; fi
            inotifyd - $files >&7 7>&- 2>/dev/null &
            listener=$!
            current=$files
        fi
        refresh=$((SECONDS + 30))
        while [ "$SECONDS" -lt "$refresh" ] && read -r -t 30 _ <&7; do
            kill -0 "$parent" 2>/dev/null || return 0
            frozen_now "$uid" || continue
            thaw_now "$uid"
            n=$((n + 1)); burst=$((burst + 1))
            if [ $((SECONDS - win)) -ge 10 ]; then win=$SECONDS; burst=1; fi
            [ "$burst" -gt 30 ] && "$SLEEP" 1 2>/dev/null
            if [ $((SECONDS - last_log)) -ge 30 ]; then
                log "thaw: 事件驱动解冻 ${n} 次"
                last_log=$SECONDS; n=0
            fi
        done
    done
}

thaw_watch_running() {
    local w
    read -r w 2>/dev/null < "$WATCHPID" || return 1
    guard_process "$w" thaw-watch
}

stop_thaw_watch() {
    local w
    read -r w 2>/dev/null < "$WATCHPID" || return 1
    guard_process "$w" thaw-watch || return 0
    # 只收本次 setsid 创建的进程组，不按名字清理其他监听者。
    kill -TERM -- "-$w" 2>/dev/null || kill "$w" 2>/dev/null
    rm -f "$WATCHPID" 2>/dev/null
}

start_thaw_watch() {  # start_thaw_watch <watchdog-pid>
    stop_thaw_watch
    setsid /system/bin/sh "$SELF" thaw-watch "$1" </dev/null >>"$LOG" 2>&1 &
    echo $! > "$WATCHPID"
    chmod 0600 "$WATCHPID" 2>/dev/null
}

# ---- 服务探针 -------------------------------------------------------------
# 服务端只监听回环，用配置文件里的端口与令牌查 /v1/meta；登录态是 logins 里的 status=1。
CONFIG=${WXGUARD_CONFIG:-/data/adb/modules/satori_wx/satori-wx.conf}
refresh_credentials() {
    [ -r "$CONFIG" ] || return 0
    local key value
    while IFS='=' read -r key value || [ -n "$key" ]; do
        case $key in
            port) is_num "$value" && PORT=$value ;;
            token) [ -n "$value" ] && TOKEN=$value ;;
        esac
    done < "$CONFIG"
    return 0
}
meta() {
    [ -n "$TOKEN" ] || return 0
    curl -fsS --max-time 6 --noproxy '*' -X POST "http://127.0.0.1:$PORT/v1/meta" \
        -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' -d '{}' 2>/dev/null
}
wx_online() {
    local body
    body=$(meta)
    case "$body" in *'"status":1,'*|*'"status":1}'*) return 0 ;; *) return 1 ;; esac
}

# ---- 系统配置应用 ---------------------------------------------------------
apply_config() {
    local uid op applied="" failed="" bucket
    uid=$(wx_uid)
    if [ -z "$uid" ]; then
        log "apply: 拿不到 $PKG 的 uid，跳过"
        return 1
    fi
    # 1) Doze 白名单（只加白名单，不动 deviceidle 全局开关）
    if dumpsys deviceidle whitelist 2>/dev/null | grep -q "$PKG"; then
        applied="$applied doze"
    elif dumpsys deviceidle whitelist +"$PKG" >/dev/null 2>&1; then
        applied="$applied doze+"
    else
        failed="$failed doze"
    fi
    # 2) 必要 AppOps：后台运行、任意后台、唤醒锁、前台服务
    for op in RUN_IN_BACKGROUND RUN_ANY_IN_BACKGROUND WAKE_LOCK START_FOREGROUND; do
        if appops set "$PKG" "$op" allow >/dev/null 2>&1; then
            applied="$applied $op"
        else
            failed="$failed $op"
        fi
    done
    # 3) App Standby Bucket 尽量 active（Doze 白名单下通常是 EXEMPTED=5，比 active=10 更高）
    bucket=$(am get-standby-bucket "$PKG" 2>/dev/null)
    if [ "$bucket" = "5" ] || [ "$bucket" = "10" ]; then
        applied="$applied bucket=$bucket"
    elif am set-standby-bucket "$PKG" active >/dev/null 2>&1; then
        applied="$applied bucket->active"
    else
        failed="$failed bucket"
    fi
    # 4) Data Saver 白名单：锁屏/省流量模式下仍允许 微信 后台联网
    if cmd netpolicy add restrict-background-whitelist "$uid" >/dev/null 2>&1; then
        applied="$applied netpolicy"
    else
        failed="$failed netpolicy"
    fi
    # 5) 厂商自启动/关联启动（best-effort，只在 QGGUARD_OEM=1 时尝试）
    if [ "$OEM" = "1" ]; then
        for op in AUTO_START BACKGROUND_START_ACTIVITY START_ACTIVITIES_FROM_BACKGROUND ALLOW_START_FOREGROUND_SERVICE; do
            appops set "$PKG" "$op" allow >/dev/null 2>&1 && applied="$applied $op"
        done
    fi
    log "apply: uid=$uid 已应用:${applied:- 无}${failed:+ 失败:$failed}"
}

# ---- 重启预算 / 退避 / 连续崩溃保护 --------------------------------------
restart_history() {
    [ -r "$RESTARTS" ] || return 0
    awk -v t="$(now)" -v w="$RESTART_WINDOW" '$1 > t - w { print $1 }' "$RESTARTS" 2>/dev/null
}

record_restart() {
    local keep
    keep=$(restart_history)
    { printf '%s\n' "$keep"; now; } | grep -v '^$' | sort -n > "$RESTARTS.tmp" 2>/dev/null
    mv "$RESTARTS.tmp" "$RESTARTS" 2>/dev/null
    chmod 0600 "$RESTARTS" 2>/dev/null
}

last_restart() { num LAST_RESTART; }

restarts_in_window() {
    [ -r "$RESTARTS" ] || { printf 0; return; }
    awk -v t="$(now)" -v w="$CRASH_WINDOW" '$1 > t - w { n++ } END { print n + 0 }' "$RESTARTS" 2>/dev/null
}

compute_backoff() {
    local n b i
    n=$(num CONSEC_FAIL)
    b=$BACKOFF_BASE; i=0
    while [ "$i" -lt "$n" ] && [ "$b" -lt "$BACKOFF_MAX" ]; do b=$((b * 2)); i=$((i + 1)); done
    [ "$b" -gt "$BACKOFF_MAX" ] && b=$BACKOFF_MAX
    printf '%s' "$b"
}

# 能不能重启。能则返回 0；不能则把原因写进 CAN_REASON。
can_restart() {
    local lr gap backoff n waited
    lr=$(last_restart)
    backoff=$(compute_backoff)
    gap=$MIN_GAP
    [ "$backoff" -gt "$gap" ] && gap=$backoff
    if [ "$lr" -gt 0 ]; then
        waited=$(( $(now) - lr ))
        if [ "$waited" -lt "$gap" ]; then
            CAN_REASON="冷却中（还差 $((gap - waited))s，退避 ${backoff}s）"
            return 1
        fi
    fi
    n=$(restart_history | grep -c . 2>/dev/null | tr -d ' ')
    is_num "$n" || n=0
    if [ "$n" -ge "$MAX_RESTARTS" ]; then
        CAN_REASON="每小时预算用尽（$n/$MAX_RESTARTS）"
        return 1
    fi
    return 0
}

# ---- 拉起 / 暂停 ----------------------------------------------------------
start_wx() {  # start_wx <原因> [force]
    local why=$1 force=${2:-}
    armed || return 0
    if [ "$RESPECT_FORCE_STOP" = 1 ] && wx_user_stopped; then do_pause user-force-stop; return; fi
    if [ "$force" = "force" ]; then
        log "restart: $why（强停后拉起）"
        am force-stop "$PKG" >/dev/null 2>&1
        "$SLEEP" 3 2>/dev/null
    else
        log "restart: $why"
    fi
    armed || return 0
    monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
    lock
    record_restart
    state_set LAST_RESTART "$(now)"
    state_set CONSEC_FAIL "$(( $(num CONSEC_FAIL) + 1 ))"
    need_reset=1
    unlock
    "$SLEEP" 8 2>/dev/null
    if [ -z "$(wx_main_pids)" ]; then
        log "restart: 拉起 8 秒后还没看到主进程，交给下一轮判据"
    else
        log "restart: 主进程已出现"
    fi
    "$SLEEP" "$RECOVER_WAIT" 2>/dev/null
}

do_pause() {  # do_pause <reason>
    local p
    lock
    set_mode PAUSED "$1"
    p=$(daemon_pid)
    unlock
    log "pause: 转入 PAUSED（原因：$1）"
    if [ "$p" != "$$" ] && guard_process "$p" run; then
        kill "$p" 2>/dev/null
        "$SLEEP" 2 2>/dev/null
        guard_process "$p" run && kill -9 "$p" 2>/dev/null
    fi
    [ "$p" != "$$" ] && rm -f "$PIDFILE" 2>/dev/null
    return 0
}

# ---- watchdog 主循环 ------------------------------------------------------
run() {
    lock
    if daemon_running; then
        unlock
        log "watchdog: 已在运行 pid=$(daemon_pid)，本次不重复启动"
        return 0
    fi
    if ! armed; then unlock; return 0; fi
    echo $$ > "$PIDFILE"
    chmod 0600 "$PIDFILE" 2>/dev/null
    unlock
    trap 'stop_thaw_watch; rm -f "$PIDFILE" 2>/dev/null; log "watchdog: 收到停止信号，退出"; exit 0' TERM INT HUP
    log "watchdog start pid=$$ interval=${INTERVAL}s gap=${MIN_GAP}s max=${MAX_RESTARTS}/h crash=${CRASH_LIMIT}/${CRASH_WINDOW}s version=$VERSION"

    unresponsive=0
    offline=0
    last_thaw=0
    need_reset=$(num CONSEC_FAIL)
    prepare_wait
    while :; do
        armed || { log "watchdog: MODE=$(cur_mode)，退出"; break; }
        thaw_watch_running || start_thaw_watch $$
        tick
        nap "$INTERVAL" || break
    done
    stop_thaw_watch
    rm -f "$PIDFILE" 2>/dev/null
    log "watchdog stop pid=$$"
}

tick() {
    local pid uid hz online_flag lr lo
    refresh_host
    pid=$host_pid
    uid=$host_uid

    # 用户在系统设置里强停：默认尊重并转入 PAUSED，绝不跟用户抢。
    if [ -z "$pid" ] && [ "$RESPECT_FORCE_STOP" = "1" ] && wx_user_stopped; then
        do_pause "user-force-stop"
        return
    fi

    # 1) 进程不在 —— 崩溃或被系统回收
    if [ -z "$pid" ]; then
        note_online false
        unresponsive=0
        offline=0
        lr=$(last_restart)
        if [ "$lr" -gt 0 ] && [ $(( $(now) - lr )) -lt "$GRACE" ]; then
            log "dead: 进程不在，但距上次拉起 $(( $(now) - lr ))s < ${GRACE}s，等它启动"
            return
        fi
        if ! device_online; then
            log "skip: 进程不在但设备无网，先不动"
            return
        fi
        if [ "$(restarts_in_window)" -ge "$CRASH_LIMIT" ]; then
            log "quarantine: ${CRASH_WINDOW}s 内已拉起 $(restarts_in_window) 次，判定连续崩溃"
            do_pause "crash-loop"
            return
        fi
        if ! can_restart; then
            log "skip: 进程不在但$CAN_REASON"
            return
        fi
        start_wx "进程不在（崩溃或被回收）"
        return
    fi

    # 2) 先解冻再探测，避免白等 HTTP 超时。
    fast_thaw
    refresh_credentials
    if [ -z "$TOKEN" ] || ! command -v curl >/dev/null; then
        [ "${probe_missing:-0}" = 1 ] || log "skip: 缺少 curl 或模块配置，不据此重启"
        probe_missing=1
        return
    fi
    probe_missing=0
    hz=$(meta)
    if [ "$?" = 22 ]; then
        # HTTP 能应答但拒绝配置时重启宿主无益。
        [ "${probe_rejected:-0}" = 1 ] || log "skip: /v1/meta 被拒绝，请检查模块配置"
        probe_rejected=1
        unresponsive=0 offline=0
        note_online false
        return
    fi
    probe_rejected=0
    online_flag=false
    case "$hz" in *'"status":1,'*|*'"status":1}'*) online_flag=true ;; esac
    note_online "$online_flag"

    # 3) 进程在但被冻住：只解冻，不因为冻结就强杀重启；同一冷却期内不重复写。
    if wx_frozen "$pid" "$uid"; then
        if [ $(( $(now) - last_thaw )) -ge "$THAW_COOLDOWN" ]; then
            last_thaw=$(now)
            thaw_wx "$uid" "wchan/cgroup.freeze"
        fi
        return
    fi

    # 4) 稳定够久：重置连续失败与退避
    if [ "${need_reset:-0}" -gt 0 ] && lr=$(last_restart) && [ "$lr" -gt 0 ] &&
            [ $(( $(now) - lr )) -gt "$STABLE_WINDOW" ] && [ "$online_flag" = true ]; then
        lock
        state_set CONSEC_FAIL 0 && need_reset=0
        unlock
        log "recover: 已稳定运行超过 ${STABLE_WINDOW}s，重置连续失败与退避"
    fi

    # 5) 进程在、没被冻，但服务不回话 —— 判定挂死，按预算强拉起
    if [ -z "$hz" ]; then
        offline=0
        unresponsive=$((unresponsive + 1))
        log "unresponsive: /v1/meta 无响应 ${unresponsive}/${UNRESPONSIVE_LIMIT}"
        if [ "$unresponsive" -ge "$UNRESPONSIVE_LIMIT" ]; then
            unresponsive=0
            if ! can_restart; then
                log "skip: 端口一直无响应但$CAN_REASON"
                return
            fi
            start_wx "端口持续无响应" force
        fi
        return
    fi
    unresponsive=0

    if [ "$online_flag" = "true" ]; then
        offline=0
        return
    fi

    # 6) 进程在、服务在，但不在线（掉登录）。只在「最近在线过」时才尝试自动登录，
    #    否则开机等扫码会被误判成故障、反复重启。
    offline=$((offline + 1))
    log "offline: 未登录 online=false ${offline}/${OFFLINE_LIMIT}"
    if [ "$offline" -lt "$OFFLINE_LIMIT" ]; then
        return
    fi
    offline=0
    lo=$(num LAST_ONLINE)
    if [ "$lo" -eq 0 ] || [ $(( $(now) - lo )) -gt "$OFFLINE_RESTART_WINDOW" ]; then
        log "skip: 已离线但最近没在线过，不自动重启，等人工登录"
        return
    fi
    if ! device_online; then
        log "skip: 已离线但设备无网，先不动"
        return
    fi
    if [ "$(restarts_in_window)" -ge "$CRASH_LIMIT" ]; then
        log "quarantine: 反复掉线，${CRASH_WINDOW}s 内已拉起 $(restarts_in_window) 次"
        do_pause "crash-loop"
        return
    fi
    if ! can_restart; then
        log "skip: 已离线但$CAN_REASON"
        return
    fi
    start_wx "在线掉登录，触发自动登录"
}

# ---- 状态输出 -------------------------------------------------------------
sanitize() { printf '%s' "$1" | tr -d '"\\' | tr '\n' ' '; }

print_status_json() {
    local mode p running since reason qpid uid online frozen restarts backoff lr lo
    mode=$(cur_mode)
    p=$(daemon_pid); running=false
    daemon_running && running=true
    since=$(num SINCE)
    reason=$(state_get REASON)
    qpid=$(wx_main_pids | head -1)
    uid=$(wx_uid)
    frozen=false
    [ -n "$qpid" ] && wx_frozen "$qpid" "$uid" && frozen=true
    refresh_credentials
    online=false
    wx_online && online=true
    restarts=$(restart_history | grep -c . 2>/dev/null | tr -d ' '); is_num "$restarts" || restarts=0
    backoff=$(compute_backoff)
    lr=$(last_restart); lo=$(num LAST_ONLINE)
    [ "$online" = true ] && lo=$(now)
    printf '{"mode":"%s","version":%s,"running":%s,"pid":%s,"since":%s,"reason":"%s",' \
        "$mode" "$VERSION" "$running" "${p:-0}" "$since" "$(sanitize "$reason")"
    printf '"wx_alive":%s,"wx_pid":%s,"wx_frozen":%s,"online":%s,' \
        "$([ -n "$qpid" ] && echo true || echo false)" "${qpid:-0}" "$frozen" "$online"
    printf '"thaw_watch":%s,' "$(thaw_watch_running && echo true || echo false)"
    printf '"restarts_1h":%s,"consec_fail":%s,"backoff_s":%s,"last_restart":%s,"last_online":%s,' \
        "$restarts" "$(num CONSEC_FAIL)" "$backoff" "$lr" "$lo"
    printf '"log":"%s"}\n' "$(sanitize "$LOG")"
}

print_status() {
    local mode p qpid uid online frozen restarts backoff lr dead
    mode=$(cur_mode); p=$(daemon_pid)
    qpid=$(wx_main_pids | head -1); uid=$(wx_uid)
    frozen=no
    [ -n "$qpid" ] && wx_frozen "$qpid" "$uid" && frozen=yes
    refresh_credentials
    online=no
    wx_online && online=yes
    restarts=$(restart_history | grep -c . 2>/dev/null | tr -d ' '); is_num "$restarts" || restarts=0
    backoff=$(compute_backoff); lr=$(last_restart)
    dead=""
    if [ -n "$p" ] && ! daemon_running; then dead=" 已死"; fi
    echo "wxguard: $mode  (daemon pid ${p:-none}${dead})"
    echo "  原因      $(state_get REASON)  ·  自 epoch $(num SINCE)"
    echo "  累计      ARMED $(num ARMS) 次 / PAUSED $(num PAUSES) 次"
    echo "  微信        pid=${qpid:-none}  冻结=$frozen  在线=$online"
    echo "  冻结监听  $(thaw_watch_running && echo 运行中 || echo 未运行)"
    echo "  重启      最近1h=$restarts 次  连续失败=$(num CONSEC_FAIL)  当前退避=${backoff}s  上次=$lr"
    echo "  日志      $LOG"
}

# ---- 命令 -----------------------------------------------------------------
cmd_start() {
    state_init
    lock
    set_mode ARMED "start"
    unlock
    log "start: 进入 ARMED"
    apply_config
    if daemon_running; then
        log "start: watchdog 已在运行 pid=$(daemon_pid)"
        return 0
    fi
    setsid "$SELF" run </dev/null >>"$LOG" 2>&1 &
    "$SLEEP" 1 2>/dev/null
    if daemon_running; then
        log "start: watchdog pid=$(daemon_pid)"
        return 0
    fi
    log "start: watchdog 没能起来，直接后台兜底一次"
    "$SELF" run </dev/null >>"$LOG" 2>&1 &
}

cmd_stop() {
    state_init
    log "stop: 用户请求停止保活（不关闭微信）"
    do_pause "user-stop"
}

cmd_kill() {
    state_init
    log "kill: 停止保活并关闭微信"
    do_pause "user-stop-kill"
    "$SLEEP" 1 2>/dev/null
    am force-stop "$PKG" >/dev/null 2>&1
    "$SLEEP" 2 2>/dev/null
    if [ -n "$(wx_any_pids)" ]; then
        log "kill: force-stop 后仍有微信进程，补 kill -9"
        for x in $(wx_any_pids); do kill -9 "$x" 2>/dev/null; done
    fi
    log "kill: 微信 已停止"
}

cmd_restart() {
    state_init
    local m
    m=$(cur_mode)
    log "restart: 重启 watchdog（保持 $m）"
    do_pause "restart"
    if [ "$m" = "ARMED" ]; then
        cmd_start
    fi
}

cmd_toggle() {
    state_init
    if [ "$(cur_mode)" = "ARMED" ]; then cmd_stop; else cmd_start; fi
    print_status
}

cmd_boot() {
    local n=0 m
    while [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ] && [ "$n" -lt 120 ]; do
        "$SLEEP" 5 2>/dev/null; n=$((n + 1))
    done
    # 等首次解锁。加密目录未挂载时启动宿主只会消耗重试预算。
    while [ "$(getprop sys.user.0.ce_available 2>/dev/null)" = false ]; do "$SLEEP" 10; done
    "$SLEEP" 15 2>/dev/null
    state_init
    m=$(cur_mode)
    log "boot: 恢复上次状态 MODE=$m"
    if [ "$m" = "ARMED" ]; then
        apply_config
        setsid "$SELF" run </dev/null >>"$LOG" 2>&1 &
    fi
}

cmd_check() {
    state_init
    echo "mode=$(cur_mode) pid=$(daemon_pid) running=$(daemon_running && echo yes || echo no)"
    echo "wx_main=$(wx_main_pids | tr '\n' ' ')"
    echo "wx_uid=$(wx_uid)"
    echo "user_stopped=$(wx_user_stopped && echo yes || echo no)"
    echo "restarts_1h=$(restart_history | grep -c .)"
    echo "restarts_window=$(restarts_in_window) (limit $CRASH_LIMIT/$CRASH_WINDOW)"
    echo "consec_fail=$(num CONSEC_FAIL) backoff=$(compute_backoff) last_restart=$(last_restart)"
    echo "device_online=$(device_online && echo yes || echo no)"
    echo "meta=$(meta)"
    echo "online=$(wx_online && echo yes || echo no)"
}

cmd_log() { tail -n "${1:-40}" "$LOG" 2>/dev/null; }

usage() { sed -n '2,45p' "$SELF" | grep '^#' | sed 's/^# \{0,1\}//'; }

main() {
    refresh_credentials
    state_init
    case "${1:-status}" in
        start|arm)      cmd_start ;;
        stop|pause)     cmd_stop ;;
        kill)           cmd_kill ;;
        restart)        cmd_restart ;;
        toggle)         cmd_toggle ;;
        boot)           cmd_boot ;;
        run)            run ;;
        thaw-watch)     thaw_watch "${2:-0}" ;;
        once|check)     cmd_check ;;
        apply)          apply_config ;;
        status)
            if [ "${2:-}" = "--json" ]; then print_status_json; else print_status; fi ;;
        log)            cmd_log "${2:-40}" ;;
        version)        echo "$VERSION" ;;
        help|-h|--help) usage ;;
        *) echo "wxguard: 未知命令 $1" >&2; usage >&2; exit 2 ;;
    esac
}

# WXGUARD_LIB_ONLY=1 时只加载函数，不执行命令（tests/wxguard-test.sh 用）。
[ "${WXGUARD_LIB_ONLY:-0}" = "1" ] || main "$@"
