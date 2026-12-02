#!/system/bin/sh
# Sourced by the Magisk/KernelSU module installer.
SKIPUNZIP=0
[ "$ARCH" = arm64 ] || abort "此模块仅支持 arm64"
[ "${API:-0}" -ge 26 ] || abort "此模块需要 Android 8.0 或更新版本"
[ -s "$MODPATH/zygisk/arm64-v8a.so" ] || abort "安装包缺少 Zygisk 库"
[ "$(cat "$MODPATH/zn_modules.txt" 2>/dev/null)" = 'name=com.tencent.mm zygisk/arm64-v8a.so' ] \
    || abort "安装包缺少正确的 Zygisk Next 作用域表"
if [ ! -f /data/adb/modules/zygisksu/module.prop ] &&
   [ ! -f /data/adb/modules_update/zygisksu/module.prop ]; then
    ui_print "提示：未检测到 Zygisk Next；安装并启用后再重启。"
fi
ui_print "知言：安装微信 8.0.80 原生 Satori 服务端"
old_config=/data/adb/modules/satori_wx/satori-wx.conf
if [ -f "$old_config" ]; then
    cp "$old_config" "$MODPATH/satori-wx.conf" || abort "无法保留配置"
else
    token=$(od -An -N32 -tx1 /dev/urandom | tr -d ' \n')
    [ "${#token}" -eq 64 ] || abort "无法生成访问令牌"
    (umask 077; printf 'port=5601\ntoken=%s\n' "$token" > "$MODPATH/satori-wx.conf") || abort "无法写入配置"
fi
set_perm_recursive "$MODPATH" 0 0 0755 0644
for script in service.sh action.sh uninstall.sh ctl.sh wxguard.sh; do
    set_perm "$MODPATH/$script" 0 0 0755
done
set_perm "$MODPATH/satori-wx.conf" 0 0 0600
ui_print "默认监听 127.0.0.1:5601；令牌保存在模块目录 satori-wx.conf"
