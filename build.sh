#!/data/data/com.termux/files/usr/bin/bash
# Termux arm64 native build. No JDK, SDK, D8, DEX or shared C++ runtime.
set -euo pipefail
SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
R=${SATORI_WX_ROOT:-$SCRIPT_DIR}
VERSION=$(sed -n 's/^version=//p' "$R/module.prop")
VERSION_NUM=${VERSION#v}
[[ $VERSION_NUM =~ ^[0-9]+(\.[0-9]+)+$ ]] || { echo "module.prop 的 version 无效：$VERSION" >&2; exit 1; }
CACHE_ROOT=${SATORI_CACHE_ROOT:-${XDG_CACHE_HOME:-$HOME/.cache}/araea}
# Build output lives in the cache by default. Set SATORI_WX_OUT explicitly when a release job
# needs a staging directory. This keeps APK/zip/object/log output out of the source checkout.
OUT=${SATORI_WX_OUT:-$CACHE_ROOT/satori-wx/$VERSION}
CXX=${CXX:-clang++}
CC=${CC:-clang}
if [ $# -ne 0 ]; then echo "usage: $0" >&2; exit 2; fi
mkdir -p "$OUT"
OUT=$(CDPATH='' cd -- "$OUT" && pwd)
OBJ="$OUT/obj"
mkdir -p "$OBJ"
FLAGS=(-std=c++20 -O2 -fPIC -fvisibility=hidden -fno-exceptions -fno-rtti
       -fno-threadsafe-statics -nostdinc++ -nostdlib++ -Wall -Wextra -Werror
       "-DSATORI_WX_VERSION=\"$VERSION_NUM\"" -I "$R/native")
FLAGS_KEY=$(printf '%q ' "$CXX" "${FLAGS[@]}" "$R" | sha256sum | awk '{print $1}')
STAMP="$OBJ/.flags-$FLAGS_KEY"
if [ ! -f "$STAMP" ]; then
    find "$OBJ" -type f -delete
    : > "$STAMP"
fi
WORK=$(mktemp -d "$OUT/.native-XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
mkdir -p "$WORK/module/zygisk"

compile_cpp() {
    local src="$1" obj="$OBJ/$(basename "$1" .cpp).o" dep="$OBJ/$(basename "$1" .cpp).d"
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || { [ -f "$dep" ] && find "$R/native" -name '*.h' -newer "$obj" | grep -q .; }; then
        "$CXX" "${FLAGS[@]}" -MMD -MF "$dep" -c "$src" -o "$obj"
    fi
    printf '%s\n' "$obj"
}
compile_cjson() {
    local src="$R/native/vendor/cjson/cJSON.c" obj="$OBJ/cJSON.o"
    if [ ! -f "$obj" ] || [ "$src" -nt "$obj" ] || find "$R/native/vendor/cjson" -name '*.h' -newer "$obj" | grep -q .; then
        "$CC" -std=c11 -O2 -fPIC -fvisibility=hidden -DCJSON_HIDE_SYMBOLS -DCJSON_NESTING_LIMIT=16 \
            -MMD -MF "$OBJ/cJSON.d" -c "$src" -o "$obj"
    fi
    printf '%s\n' "$obj"
}
# 协议与服务端核心：模块、宿主侧自检与探针工具共用同一份源码。
SERVER_CORE=(server protocol multipart upload_stream tempstore webhook stealth media)
MODULE_ONLY=(
    module wx_account wx_adapter wx_live wx_watch wx_store wx_backend wx_capabilities
    wx_send wx_send_media wx_names mp4_probe wx_voice audio_pcm wx_forward wx_room wx_pat
    wx_message wx_events wx_media xml_lite wx_keepalive wx_key wcdb wx_paths
)
sources() {
    local name
    for name in "$@"; do printf '%s\n' "$R/native/$name.cpp"; done
}
mapfile -t CORE_SRC < <(sources "${SERVER_CORE[@]}")
mapfile -t MODULE_SRC < <(sources "${MODULE_ONLY[@]}")
mapfile -t CORE < <(for src in "${CORE_SRC[@]}"; do compile_cpp "$src"; done)
mapfile -t MODULE < <(for src in "${MODULE_SRC[@]}"; do compile_cpp "$src"; done)
CJSON_OBJ=$(compile_cjson)
"$CXX" "${FLAGS[@]}" -shared "${MODULE[@]}" "${CORE[@]}" "$CJSON_OBJ" \
    -Wl,--no-undefined,-z,relro,-z,now,-z,max-page-size=16384 \
    -Wl,--version-script="$R/native/zygisk.map" -llog -ldl \
    -o "$WORK/module/zygisk/arm64-v8a.so"
python3 - "$WORK/module/zygisk/arm64-v8a.so" "$VERSION_NUM" <<'PYVERIFY'
import sys
blob = open(sys.argv[1], 'rb').read()
if sys.argv[2].encode('ascii') + b'\0' not in blob:
    sys.exit('模块内运行时版本号与 module.prop 不一致：' + sys.argv[2])
PYVERIFY
DEVICE_OBJ=$(compile_cpp "$R/tools/device_verify.cpp")
ACCOUNT_OBJ=$(compile_cpp "$R/tools/account_probe.cpp")
WCDB_PROBE_OBJ=$(compile_cpp "$R/tools/wcdb_probe.cpp")
WXNAMES_OBJ=$(compile_cpp "$R/tools/wxnames_check.cpp")
DERIVE_OBJ=$(compile_cpp "$R/native/wx_derive.cpp")
DEX_OBJ=$(compile_cpp "$R/native/wx_dex.cpp")
NAMES_OBJ=$(compile_cpp "$R/native/wx_names.cpp")
"$CXX" "${FLAGS[@]}" "$DEVICE_OBJ" "${CORE[@]}" "$CJSON_OBJ" -Wl,--no-undefined -o "$OUT/satori-wx-check"
"$CXX" "${FLAGS[@]}" "$ACCOUNT_OBJ" "$OBJ/wx_account.o" "$OBJ/protocol.o" "$OBJ/wx_capabilities.o" "$OBJ/media.o" "$CJSON_OBJ" -Wl,--no-undefined -o "$OUT/satori-wx-account"
"$CXX" "${FLAGS[@]}" "$WCDB_PROBE_OBJ" "$OBJ/wcdb.o" -Wl,--no-undefined -ldl -o "$OUT/satori-wx-wcdb"
"$CXX" "${FLAGS[@]}" "$WXNAMES_OBJ" "$DERIVE_OBJ" "$DEX_OBJ" "$NAMES_OBJ" \
    -Wl,--no-undefined -ldl -o "$OUT/wxnames_check"
# 管理页静态文件：有 esbuild 时从 webroot-src 重新压缩生成 webroot/。
if [ -x "$R/tools/build-webui.sh" ] && command -v esbuild >/dev/null 2>&1; then
    "$R/tools/build-webui.sh" >/dev/null
fi
cp "$R/module.prop" "$R/customize.sh" "$R/service.sh" "$R/action.sh" "$R/uninstall.sh" "$R/ctl.sh" "$R/tools/wxguard.sh" "$WORK/module/"
# Standard Zygisk app module, not a ZN service module. No system overlay.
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
unzip -Z1 "$WORK/artifact.zip" | grep -Fx 'zygisk/arm64-v8a.so' >/dev/null
# Replace only owned build outputs; old versioned ZIPs remain available for rollback.
rm -rf -- "$OUT/module-server"
mv "$WORK/module" "$OUT/module-server"
mv "$WORK/artifact.zip" "$ZIP"
printf 'built: %s\n' "$ZIP"
