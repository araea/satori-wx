#include "wx_names.h"
#include <string.h>

namespace satori {
namespace {
constexpr WxNames kBuiltin = {kWxBuiltinLabel,
                              {
#define X(key, value) value,
                                  WX_NAME_LIST(X)
#undef X
                              }};
constexpr const char *kIds[kWxKeyCount] = {
#define X(key, value) #key,
    WX_NAME_LIST(X)
#undef X
};

} // namespace

const WxNames &WxNamesNewestBuiltin() { return kBuiltin; }

const WxNames *WxNamesByLabel(const char *label) {
    return label && !strcmp(kBuiltin.label, label) ? &kBuiltin : nullptr;
}

const char *WxKeyId(WxKey key) { return key >= 0 && key < kWxKeyCount ? kIds[key] : ""; }

int WxKeyByName(const char *id) {
    if (!id) return -1;
    for (int i = 0; i < kWxKeyCount; ++i)
        if (!strcmp(kIds[i], id)) return i;
    return -1;
}

const char *WxSlash(const char *dotted, char *out, size_t size) {
    if (!size) return out;
    size_t n = 0;
    for (; dotted && dotted[n] && n + 1 < size; ++n) out[n] = dotted[n] == '.' ? '/' : dotted[n];
    out[n] = 0;
    return out;
}

const char *WxClassDesc(const char *dotted, char *out, size_t size) {
    if (size < 4) {
        if (size) out[0] = 0;
        return out;
    }
    out[0] = 'L';
    WxSlash(dotted, out + 1, size - 2);
    const size_t n = strlen(out);
    out[n] = ';';
    out[n + 1] = 0;
    return out;
}
} // namespace satori
