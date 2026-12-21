#!/system/bin/sh
# 知言的管理入口：模块管理器里的网页界面（webroot/）只通过它读写，每个动作一条子命令。
#
#   ctl.sh probe                  一次快照：模块、配置、开关、微信进程、看守、模块发布的状态与服务的实时应答
#   ctl.sh write-conf <base64>    原子写入 satori-wx.conf（有待生效的模块更新时一并写入）
#   ctl.sh set-enabled 0|1        模块主开关；关闭时暂停看守，重新开启时恢复关闭前的看守
#   ctl.sh guard start|stop       保活看守
#   ctl.sh open | restart | app-settings    打开微信 / 重新启动微信 / 微信的应用详情
#   ctl.sh notify-settings         打开微信的通知设置（权限与「知言服务状态」渠道）
#   ctl.sh update-check [cloud] | update-install <url> <sha256> | reboot
#   ctl.sh purge                  清掉微信目录里属于模块的东西（卸载模块前用）
#
# 输出是 key=value 行，任意文本走 base64。参数都由界面生成，这里仍逐一校验。
MODDIR=${0%/*}
case $MODDIR in /*) ;; *) MODDIR=$(cd "$MODDIR" && pwd) ;; esac

# Android 11 起每个应用有自己的挂载命名空间，管理器给的 root shell 可能沿用它：那里看不到微信的数据目录。
if [ -z "$SATORI_CTL_NS" ] && [ "$(readlink /proc/self/ns/mnt)" != "$(readlink /proc/1/ns/mnt 2>/dev/null)" ]; then
    export SATORI_CTL_NS=1
    for n in /system/bin/nsenter /data/adb/ksu/bin/busybox /data/adb/ap/bin/busybox /data/adb/magisk/busybox; do
        [ -x "$n" ] || continue
        case $n in */nsenter) exec "$n" -t 1 -m -- /system/bin/sh "$0" "$@" ;; *) exec "$n" nsenter -t 1 -m -- /system/bin/sh "$0" "$@" ;; esac
    done
fi

ID=satori_wx
PKG=com.tencent.mm
M=/data/adb/modules/$ID
U=/data/adb/modules_update/$ID
DATA=/data/user/0/$PKG
# 宿主私有目录里的落盘根。不带模块名：微信随时能看见自己的 files/，名字里写模块名等于
# 把模块写在宿主的目录上。目录由模块进程自己建，这里只补 0700 与属主。
STATE_DIR=$DATA/files/.svc
FLAG=$STATE_DIR/enabled
PUBLISHED=$STATE_DIR/state.json
G=/data/adb/satori-wx
GUARD=$G/wxguard.sh
CONF=$M/satori-wx.conf

b64() { base64 -w 0 2>/dev/null || base64; }
prop() { sed -n "s/^$1=//p" "$2" 2>/dev/null | head -n 1; }
conf_key() { sed -n "s/^$1=//p" "$CONF" 2>/dev/null | head -n 1 | tr -d '\r'; }

guard() { [ -f "$GUARD" ] || GUARD=$MODDIR/wxguard.sh; /system/bin/sh "$GUARD" "$@"; }

# 调服务：POST /v1/<路径>，打印正文，最后一行是 HTTP 状态码；连不上时 curl 的退出码记在 $FAIL。
api() {
    if [ -n "${PROBE_PORT:-}" ]; then
        port=$PROBE_PORT; token=$PROBE_TOKEN
    else
        port=$(conf_key port); port=${port:-5601}
        token=$(conf_key token)
    fi
    data=$2; [ -n "$data" ] || data='{}'
    curl --noproxy '*' -s -m 3 -X POST -H "Authorization: Bearer $token" -H 'Content-Type: application/json' \
        -d "$data" -w '\n%{http_code}' "http://127.0.0.1:$port/v1/$1" 2>/dev/null
}

probe() {
    now=$(date +%s)
    [ -d "$M" ] && echo module=1
    [ -f "$M/disable" ] && echo disabled=1
    [ -f "$M/remove" ] && echo removing=1
    { [ -d "$U" ] || [ -f "$M/update" ]; } && echo update=1
    echo "version=$(prop version "$M/module.prop")"
    echo "version_code=$(prop versionCode "$M/module.prop")"
    if [ -f "$U/module.prop" ]; then
        echo "update_version=$(prop version "$U/module.prop")"
        echo "update_code=$(prop versionCode "$U/module.prop")"
    fi
    [ -f "$CONF" ] && echo "conf=$(b64 < "$CONF")"
    [ -f "$FLAG" ] && echo "enabled=$(cat "$FLAG")"
    # 安装包版本 60 秒缓存：页面每 4 秒探测一次，dumpsys 不必跟着每一拍执行。
    pv=""; pc=""; pt=0
    if [ -r "$G/pkg.cache" ]; then
        IFS='|' read -r pv pc pt < "$G/pkg.cache" 2>/dev/null || true
        case "$pt" in ''|*[!0-9]*) pt=0 ;; esac
        [ $((now - pt)) -lt 60 ] || { pv=""; pc=""; }
    fi
    if [ -z "$pv" ]; then
        pkg_info=$(dumpsys package "$PKG" 2>/dev/null)
        pv=$(printf '%s\n' "$pkg_info" | sed -n 's/^ *versionName=//p' | head -n 1)
        pc=$(printf '%s\n' "$pkg_info" | sed -n 's/^ *versionCode=\([0-9][0-9]*\).*/\1/p' | head -n 1)
        if [ -n "$pv" ]; then
            mkdir -p "$G" 2>/dev/null
            t="$G/.pkg.cache.$$"
            printf '%s|%s|%s\n' "$pv" "$pc" "$now" > "$t" 2>/dev/null &&
                mv -f "$t" "$G/pkg.cache" 2>/dev/null || rm -f "$t" 2>/dev/null
        fi
    fi
    if [ -n "$pv" ]; then
        echo installed=1
        echo "wechat_version=$pv"
        [ -n "$pc" ] && echo "wechat_version_code=$pc"
    fi
    echo "android_version=$(getprop ro.build.version.release 2>/dev/null)"
    echo "android_sdk=$(getprop ro.build.version.sdk 2>/dev/null)"
    # Zygisk Next 的已加载模块列表：当前进程里没有本模块时，服务必然起不来。
    z=""
    for p in /data/adb/zygisksu/modules_info /data/adb/ksu/log/modules_info; do
        [ -r "$p" ] || continue
        while read -r mname mrest; do
            if [ "$mname" = "$ID" ]; then z=loaded; break; fi
        done < "$p"
        [ "$z" = loaded ] && break
        z=missing
    done
    [ -n "$z" ] && echo "zygisk=$z"
    if [ -f "$M/zygisk/arm64-v8a.so" ]; then echo so=1; else echo so=0; fi
    pid=$(pidof "$PKG" 2>/dev/null); pid=${pid%% *}
    echo "pid=$pid"
    # ColorOS 的 Hans 等机制会用 cgroup freezer 冻住后台微信：进程还在，服务线程却停着。
    if [ -n "$pid" ]; then
        cg=$(sed -n 's/^0:://p' /proc/$pid/cgroup 2>/dev/null)
        if [ "$(sed -n 's/^frozen //p' /sys/fs/cgroup$cg/cgroup.events 2>/dev/null)" = 1 ] \
            || grep -q freezer /proc/$pid/wchan 2>/dev/null; then echo frozen=1; fi
    fi
    # 微信自己的鉴权记录：非零 uin 表示微信里有已登录的账号（区分「没登录」与「服务没认出」）。
    sed -n 's/.*name="_auth_uin" value="\(-\{0,1\}[0-9]*\)".*/auth=\1/p' \
        "$DATA/shared_prefs/auth_info_key_prefs.xml" 2>/dev/null | head -n 1
    [ -f "$PUBLISHED" ] && echo "published=$(b64 < "$PUBLISHED")"
    if [ -r "$G/guard.state" ]; then
        while IFS='=' read -r gk gv; do
            case $gk in
                MODE) echo "guard=$gv" ;;
                REASON) echo "guard_reason=$gv" ;;
            esac
        done < "$G/guard.state"
    fi
    gp=""; read -r gp < "$G/guard.pid" 2>/dev/null || true
    if [ -n "$gp" ] && [ -r "/proc/$gp/cmdline" ]; then
        cmd=$(tr '\0' ' ' < "/proc/$gp/cmdline" 2>/dev/null)
        case "$cmd" in *wxguard.sh*run*) echo guard_running=1 ;; esac
    fi
    # pid 文件可能是旧的（进程号被别的进程用了）：认命令行里的 thaw-watch。
    w=""; read -r w < "$G/guard.thaw.pid" 2>/dev/null || true
    if [ -n "$w" ] && [ -r "/proc/$w/cmdline" ]; then
        cmd=$(tr '\0' ' ' < "/proc/$w/cmdline" 2>/dev/null)
        case "$cmd" in *thaw-watch*) echo guard_watch=1 ;; esac
    fi
    if [ -r "$G/guard.restarts" ]; then
        n=0
        while read -r ts _; do
            case "$ts" in ''|*[!0-9]*) continue ;; esac
            [ "$ts" -gt $((now - 3600)) ] && n=$((n + 1))
        done < "$G/guard.restarts"
        echo "guard_restarts_1h=$n"
    fi
    # 服务的实时应答：冻结时会超时，所以只等 3 秒。
    PROBE_PORT=5601; PROBE_TOKEN=
    if [ -r "$CONF" ]; then
        while IFS='=' read -r ck cv; do
            case $ck in
                port) PROBE_PORT=$cv ;;
                token) PROBE_TOKEN=$cv ;;
            esac
        done < "$CONF"
    fi
    if [ -n "$pid" ] && [ -f "$CONF" ]; then
        out=$(api internal/status); rc=$?
        code=$(printf '%s' "$out" | tail -n 1)
        echo "http=${code:-0}"
        echo "curl=$rc"
        if [ "$code" = 200 ]; then
            printf '%s' "$out" | sed '$d' | { printf 'status='; b64; echo; }
            meta=$(api meta)
            [ "$(printf '%s' "$meta" | tail -n 1)" = 200 ] && printf '%s' "$meta" | sed '$d' | { printf 'meta='; b64; echo; }
        fi
    fi
    echo "now=$now"
}

# 原子写入：先写同目录的临时文件、设好属主 0:0、权限 0600 与 module.prop 的 SELinux 上下文，再改名覆盖。
# 有待生效的模块更新（modules_update）时一并写入，否则重启后更新包里的旧配置会把这次修改盖掉。
write_conf() {
    text=$(printf '%s' "$1" | base64 -d 2>/dev/null) || { echo "error=配置不是有效的 base64"; return 1; }
    port=$(printf '%s\n' "$text" | sed -n 's/^port=//p')
    token=$(printf '%s\n' "$text" | sed -n 's/^token=//p')
    case $port in ''|*[!0-9]*) echo "error=端口无效"; return 1 ;; esac
    [ "$port" -ge 1024 ] && [ "$port" -le 65535 ] || { echo "error=端口须为 1024–65535"; return 1; }
    printf '%s' "$token" | grep -Eq '^[A-Za-z0-9_-]{32,128}$' || { echo "error=令牌须为 32–128 位英文字母、数字、- 或 _"; return 1; }
    umask 077
    wrote=0
    for D in "$M" "$U"; do
        [ -d "$D" ] || continue
        T=$D/.satori-wx.conf.new
        printf '%s\n' "$text" > "$T" || return 1
        chown 0:0 "$T"; chmod 0600 "$T"
        ctx=$(stat -c %C "$D/module.prop" 2>/dev/null)
        [ -n "$ctx" ] && chcon "$ctx" "$T" 2>/dev/null
        mv -f "$T" "$D/satori-wx.conf" || return 1
        wrote=1
    done
    [ "$wrote" = 1 ] || { echo "error=没有找到知言模块"; return 1; }
    echo ok=1
}

# 开关文件在微信的数据目录里，必须归微信 uid 所有并带上同一 SELinux 上下文，否则模块进程读不到。
set_enabled() {
    case $1 in 0|1) ;; *) echo "error=参数须为 0 或 1"; return 2 ;; esac
    [ -d "$DATA" ] || { echo "error=没有找到微信的数据目录"; return 1; }
    was=$(sed -n 's/^MODE=//p' "$G/guard.state" 2>/dev/null)
    dir=${FLAG%/*}
    umask 077
    parent=${dir%/*}
    owner=$(stat -c %u:%g "$DATA")
    ctx=$(stat -c %C "$DATA" 2>/dev/null)
    if ! { [ -n "$ctx" ] && [ -n "$owner" ] && [ -d "$parent" ] && [ ! -L "$parent" ] && [ ! -L "$dir" ] &&
        mkdir -p "$dir" && chmod 0700 "$dir" && chown -h "$owner" "$dir" &&
        { [ "$(stat -c %C "$dir")" = "$ctx" ] || chcon -h "$ctx" "$dir"; }; }; then
        echo "error=无法准备微信的模块状态目录"; return 1
    fi
    tmp=$(mktemp "$dir/.enabled.XXXXXX") || { echo "error=没能创建模块开关"; return 1; }
    if ! { printf '%s' "$1" > "$tmp" && chown "$owner" "$tmp" && chcon "$ctx" "$tmp" &&
        mv -fT "$tmp" "$FLAG"; }; then
        rm -f "$tmp"
        echo "error=没能写入模块开关"; return 1
    fi
    # 关闭时把看守一起暂停（否则它还在保活），并记下原来的意图；重新开启时照着恢复。
    if [ "$1" = 0 ]; then
        if [ "$was" = ARMED ]; then echo 1 > "$G/guard.resume"; guard stop >/dev/null 2>&1; else rm -f "$G/guard.resume"; fi
    elif [ -f "$G/guard.resume" ]; then
        guard start >/dev/null 2>&1 && rm -f "$G/guard.resume"
    fi
    echo ok=1
}

# 痕迹自检：把服务端的 stealth 段原样打出来（maps/线程名/环境变量/宿主目录/native）。
stealth() {
    out=$(api internal/stealth); rc=$?
    code=$(printf '%s' "$out" | tail -n 1)
    echo "http=${code:-0}"
    echo "curl=$rc"
    [ "$code" = 200 ] && printf '%s' "$out" | sed '$d'
    return 0
}

open_app() {
    am start --user 0 -n $PKG/.ui.LauncherUI >/dev/null 2>&1 \
        || monkey -p $PKG -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1
}

notify_settings() {
    am start --user 0 -a android.settings.APP_NOTIFICATION_SETTINGS \
        --es android.provider.extra.APP_PACKAGE "$PKG" >/dev/null 2>&1 \
        || am start --user 0 -a android.settings.APPLICATION_DETAILS_SETTINGS -d "package:$PKG" >/dev/null 2>&1
}

# ---- 更新：云端仅托管静态副本。管理页验签后才会请求安装，命令行默认仍取 GitHub。 ----
REPO=${ID%_*}-${ID#*_}
CLOUD=https://120.26.241.127/bot-updates/$REPO
GITHUB=https://github.com/araea/$REPO/releases/download

update_check() {
    if [ "$1" = cloud ]; then
        url=$CLOUD/latest/signed.json
        limit=6
    else
        url=$(prop updateJson "$M/module.prop")
        limit=20
    fi
    [ -n "$url" ] || { echo "error=模块没有声明 updateJson"; return 1; }
    body=$(curl -fsSL --proto '=https' --proto-redir '=https' --connect-timeout 5 --max-filesize 131072 -m "$limit" -- "$url" 2>/dev/null) ||
        { echo "error=无法读取更新清单"; return 1; }
    printf 'manifest=%s\n' "$(printf '%s' "$body" | b64)"
}

update_install() (
    url=$1 sum=$2
    case $url in "$GITHUB/"*) ;; *) echo "error=安装包来源不匹配"; exit 2 ;; esac
    path=${url#"$GITHUB/"}
    case "$ID" in
        satori_qq) pattern='^[0-9]+-[0-9]+[.][0-9]+[.][0-9]+/SatoriQQ-module[.]zip$' ;;
        satori_wx) pattern='^v[0-9]+[.][0-9]+[.][0-9]+/satori-wx-server-v[0-9]+[.][0-9]+[.][0-9]+[.]zip$' ;;
    esac
    case "$path$sum" in *[!a-zA-Z0-9./-]*) echo "error=安装参数无效"; exit 2 ;; esac
    printf '%s' "$path" | grep -Eq "$pattern" || { echo "error=安装包路径不匹配"; exit 2; }
    printf '%s' "$sum" | grep -Eq '^[0-9a-f]{64}$' || { echo "error=缺少校验值"; exit 2; }
    umask 077
    tmp=$(mktemp -d "/data/adb/$ID-update.XXXXXX") || { echo "error=无法创建更新目录"; exit 1; }
    trap 'rm -rf -- "$tmp"' EXIT
    trap 'exit 1' HUP INT TERM
    f=$tmp/module.zip
    verified=0
    error=下载失败
    for source in "$CLOUD" "$GITHUB"; do
        limit=30
        [ "$source" = "$CLOUD" ] || limit=300
        curl -fsSL --proto '=https' --proto-redir '=https' --connect-timeout 8 --max-filesize 16777216 \
            -m "$limit" -o "$f" -- "$source/$path" 2>/dev/null || continue
        if [ "$(sha256sum "$f" | cut -d ' ' -f 1)" = "$sum" ]; then
            verified=1
            break
        fi
        error=校验失败，安装包与清单不符
    done
    [ "$verified" = 1 ] || { echo "error=$error"; exit 1; }
    if [ -x /data/adb/ksud ]; then log=$(/data/adb/ksud module install "$f" 2>&1)
    elif [ -x /data/adb/apd ]; then log=$(/data/adb/apd module install "$f" 2>&1)
    elif command -v magisk >/dev/null 2>&1; then log=$(magisk --install-module "$f" 2>&1)
    else echo "error=没有找到 KernelSU、APatch 或 Magisk"; exit 1
    fi
    rc=$?
    [ "$rc" = 0 ] || { printf 'error=安装器报错：%s\n' "$(printf '%s' "$log" | tail -n 1)"; exit 1; }
    echo ok=1
)

# 清掉宿主目录里属于模块的东西：隐藏目录（开关、状态、key、缓存、日志）与旧版本留下的条目。
# 升级不需要它——模块自己会在启动时清旧路径；这里给「卸载模块前」用。
purge() {
    rm -rf "$STATE_DIR"
    for p in "$DATA"/files/satori-wx*; do
        [ -e "$p" ] && rm -rf "$p"
    done
    echo ok=1
}

case $1 in
    probe) probe ;;
    write-conf) write_conf "$2" ;;
    set-enabled) set_enabled "$2" ;;
    guard) case $2 in start|stop|kill) guard "$2" >/dev/null 2>&1 && echo ok=1 ;; *) exit 2 ;; esac ;;
    stealth) stealth ;;
    open) open_app ;;
    # 配置只在微信主进程启动时读取：结束并重新打开是让新设置生效的唯一办法。
    restart) am force-stop $PKG; sleep 1; open_app ;;
    app-settings) am start --user 0 -a android.settings.APPLICATION_DETAILS_SETTINGS -d package:$PKG >/dev/null 2>&1 ;;
    notify-settings) notify_settings ;;
    update-check) update_check "$2" ;;
    update-install) update_install "$2" "$3" ;;
    reboot) svc power reboot 2>/dev/null || reboot ;;
    purge) purge ;;
    *) echo "usage: ctl.sh probe|write-conf|set-enabled|guard|stealth|open|restart|app-settings|notify-settings|update-check|update-install|purge|reboot" >&2; exit 2 ;;
esac
