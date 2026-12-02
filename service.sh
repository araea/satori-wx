#!/system/bin/sh
# Boot hook. Restore the keep-alive guard from this release, not a stale copy.
MODDIR=${0%/*}
DIR=/data/adb/satori-wx
GUARD=$DIR/wxguard.sh
umask 077
mkdir -p "$DIR" || exit 1
TMP=$(mktemp "$DIR/.guard-XXXXXX") || exit 1
if ! cp "$MODDIR/wxguard.sh" "$TMP" || ! chmod 0700 "$TMP" || ! mv -f "$TMP" "$GUARD"; then
    rm -f "$TMP"
    exit 1
fi
/system/bin/sh "$GUARD" boot </dev/null >/dev/null 2>&1 &
