#!/data/data/com.termux/files/usr/bin/bash
# Termux arm64 native build. No JDK, SDK, D8, DEX or shared C++ runtime.
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
R=${SATORI_WX_ROOT:-$SCRIPT_DIR}
OUT=${SATORI_WX_OUT:-$R/build}
CXX=${CXX:-clang++}
CC=${CC:-clang}
if [ $# -ne 0 ]; then echo "usage: $0" >&2; exit 2; fi
mkdir -p "$OUT"
OUT=$(CDPATH='' cd -- "$OUT" && pwd)
VERSION=$(sed -n 's/^version=//p' "$R/module.prop")
WORK=$(mktemp -d "$OUT/.native-XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
mkdir -p "$WORK/module/zygisk"
FLAGS=(-std=c++20 -O2 -fPIC -fvisibility=hidden -fno-exceptions -fno-rtti
       -fno-threadsafe-statics -nostdinc++ -nostdlib++ -Wall -Wextra -Werror
       -I "$R/native")
"$CC" -std=c11 -O2 -fPIC -fvisibility=hidden -DCJSON_HIDE_SYMBOLS -DCJSON_NESTING_LIMIT=16 \
    -c "$R/native/vendor/cjson/cJSON.c" -o "$WORK/cjson.o"
# 协议与服务端核心：模块、宿主侧自检与探针工具共用同一份源码。
SERVER_CORE=(server protocol multipart upload_stream tempstore webhook)
MODULE_ONLY=(
    module wx_account wx_adapter wx_live wx_watch wx_store wx_backend wx_capabilities
    wx_send wx_send_media wx_names mp4_probe wx_voice audio_pcm wx_forward wx_room wx_pat
    wx_message wx_events wx_media media xml_lite wx_keepalive wx_key wcdb
    wx_discover wx_derive wx_dex
)
sources() {
    local name
    for name in "$@"; do printf '%s\n' "$R/native/$name.cpp"; done
}
mapfile -t CORE < <(sources "${SERVER_CORE[@]}")
mapfile -t MODULE < <(sources "${MODULE_ONLY[@]}")
"$CXX" "${FLAGS[@]}" -shared "${MODULE[@]}" "${CORE[@]}" "$WORK/cjson.o" \
    -Wl,--no-undefined,-z,relro,-z,now,-z,max-page-size=16384 \
    -Wl,--version-script="$R/native/zygisk.map" -llog -ldl \
    -o "$WORK/module/zygisk/arm64-v8a.so"
"$CXX" "${FLAGS[@]}" "$R/tools/device_verify.cpp" "${CORE[@]}" "$WORK/cjson.o" -Wl,--no-undefined -o "$OUT/satori-wx-check"
"$CXX" "${FLAGS[@]}" "$R/tools/account_probe.cpp" "$R/native/wx_account.cpp" "$R/native/protocol.cpp" \
    "$R/native/wx_capabilities.cpp" "$WORK/cjson.o" -Wl,--no-undefined -o "$OUT/satori-wx-account"
"$CXX" "${FLAGS[@]}" "$R/tools/wcdb_probe.cpp" "$R/native/wcdb.cpp" -Wl,--no-undefined -ldl -o "$OUT/satori-wx-wcdb"
"$CXX" "${FLAGS[@]}" "$R/tools/wxnames_check.cpp" "$R/native/wx_derive.cpp" "$R/native/wx_dex.cpp" "$R/native/wx_names.cpp" \
    -Wl,--no-undefined -ldl -o "$OUT/wxnames_check"
cp "$R/module.prop" "$R/customize.sh" "$R/service.sh" "$R/action.sh" "$R/uninstall.sh" "$R/ctl.sh" "$R/tools/wxguard.sh" "$WORK/module/"
cp "$R/zn_modules.txt" "$WORK/module/"
# The module contains no system overlay; Zygisk Next loads the ABI-specific library directly.
touch "$WORK/module/skip_mount"
chmod 0755 "$WORK/module/service.sh" "$WORK/module/action.sh" "$WORK/module/uninstall.sh" "$WORK/module/ctl.sh" "$WORK/module/wxguard.sh"
# 模块管理页：KernelSU / APatch 在模块列表里直接打开 webroot/index.html。
cp -r "$R/webroot" "$WORK/module/webroot"
mkdir -p "$WORK/module/licenses"
cp "$R/native/vendor/cjson/LICENSE" "$WORK/module/licenses/cJSON.txt"
sed -n '1,/^ \*\//p' "$R/native/zygisk.hpp" > "$WORK/module/licenses/Zygisk-API.txt"
patchelf --remove-rpath "$WORK/module/zygisk/arm64-v8a.so"
patchelf --remove-rpath "$OUT/satori-wx-check"; patchelf --remove-rpath "$OUT/satori-wx-account"; patchelf --remove-rpath "$OUT/satori-wx-wcdb"
python3 "$R/tools/check-native.py" "$WORK/module/zygisk/arm64-v8a.so"
ZIP="$OUT/satori-wx-server-$VERSION.zip"
(cd "$WORK/module" && zip -qr "$WORK/artifact.zip" .)
printf 'name=com.tencent.mm zygisk/arm64-v8a.so\n' | cmp -s - <(unzip -p "$WORK/artifact.zip" zn_modules.txt) \
    || { echo 'ZIP 缺少正确的 Zygisk Next 作用域表' >&2; exit 1; }
# Replace only owned build outputs; old versioned ZIPs remain available for rollback.
rm -rf -- "$OUT/module-server"
mv "$WORK/module" "$OUT/module-server"
mv "$WORK/artifact.zip" "$ZIP"
printf 'built: %s\n' "$ZIP"
