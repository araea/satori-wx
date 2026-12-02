#include "wx_names.h"
#include <stdlib.h>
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

// The discovered set is built once, published by a single pointer store and never modified again, so a
// sender that already holds a reference to an older one is not disturbed. A replaced set is leaked: it is
// a few kilobytes and replaced at most a few times per process.
const WxNames *g_found = nullptr;
const WxNames *Discovered() { return __atomic_load_n(&g_found, __ATOMIC_ACQUIRE); }
} // namespace

int WxNamesCount() { return Discovered() ? 2 : 1; }

const WxNames &WxNamesAt(int index) {
    const WxNames *found = Discovered();
    return index == 0 && found ? *found : kBuiltin;
}

const WxNames &WxNamesNewestBuiltin() { return kBuiltin; }

const WxNames *WxNamesByLabel(const char *label) {
    if (!label) return nullptr;
    const WxNames *found = Discovered();
    if (found && !strcmp(found->label, label)) return found;
    return !strcmp(kBuiltin.label, label) ? &kBuiltin : nullptr;
}

bool WxNamesInstall(const char *label, const char *const *values) {
    if (!values) return false;
    WxNames *set = static_cast<WxNames *>(calloc(1, sizeof(WxNames)));
    if (!set) return false;
    set->label = strdup(label && *label ? label : "discovered");
    int i = 0;
    if (set->label) {
        while (i < kWxKeyCount && values[i] && *values[i]) {
            if (!(set->value[i] = strdup(values[i]))) break;
            ++i;
        }
    }
    if (i == kWxKeyCount) {
        __atomic_store_n(&g_found, set, __ATOMIC_RELEASE);
        return true;
    }
    while (i > 0) free(const_cast<char *>(set->value[--i]));
    free(const_cast<char *>(set->label));
    free(set);
    return false;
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
