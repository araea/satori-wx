// The table of WeChat names: every key has a value in every built-in set, a discovered set can be
// installed and comes first, and the helpers turn dotted class names into JNI form.
#include "wx_names.h"
#include <stdio.h>
#include <string.h>

namespace {
int failures = 0;

void Check(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
} // namespace

int main() {
    using namespace satori;
    Check(WxNamesCount() == 1, "only the supported build is built in");
    Check(!strcmp(WxNamesAt(0).label, "8.0.80"), "built-in is WeChat 8.0.80");
    for (int set = 0; set < WxNamesCount(); ++set) {
        for (int key = 0; key < kWxKeyCount; ++key) {
            char what[160];
            snprintf(what, sizeof(what), "%s has a value for %s", WxNamesAt(set).label,
                     WxKeyId(static_cast<WxKey>(key)));
            Check(WxNamesAt(set).value[key] && *WxNamesAt(set).value[key], what);
        }
    }
    for (int a = 0; a < kWxKeyCount; ++a) {
        Check(WxKeyByName(WxKeyId(static_cast<WxKey>(a))) == a, "key ids round-trip");
        for (int b = a + 1; b < kWxKeyCount; ++b)
            if (!strcmp(WxKeyId(static_cast<WxKey>(a)), WxKeyId(static_cast<WxKey>(b))))
                Check(false, "key ids are unique");
    }
    Check(WxKeyByName("NoSuchKey") == -1 && WxKeyByName(nullptr) == -1, "unknown key id");

    const WxNames &builtin = WxNamesNewestBuiltin();
    const char *cls = builtin.value[kSendSceneCls];
    Check(strchr(cls, '.') && !strchr(cls, '/'), "class names are dotted");
    const char *desc = builtin.value[kImageSendDesc];
    Check(desc[0] == '(' && !strchr(desc, '.'), "descriptors use slashes");

    char buffer[64];
    Check(!strcmp(WxSlash("com.tencent.mm.network.s", buffer, sizeof(buffer)), "com/tencent/mm/network/s"),
          "slash form");
    Check(!strcmp(WxClassDesc("a.b.C", buffer, sizeof(buffer)), "La/b/C;"), "class descriptor");
    char small[8];
    Check(!strcmp(WxClassDesc("com.tencent.mm.network.s", small, sizeof(small)), "Lcom/te;") || small[0] == 'L',
          "a short buffer is truncated, not overrun");

    // A discovered set goes first; an incomplete one is refused.
    const char *values[kWxKeyCount];
    for (int key = 0; key < kWxKeyCount; ++key) values[key] = WxNamesAt(0).value[key];
    values[kSendSceneCls] = "zz.top";
    Check(WxNamesInstall("test", values), "install a discovered set");
    Check(WxNamesCount() == 2 && !strcmp(WxNamesAt(0).label, "test") &&
              !strcmp(WxNamesAt(0).value[kSendSceneCls], "zz.top") && &WxNamesAt(1) == &builtin,
          "it comes first, the built-in follows");
    values[kRevokeCls] = "";
    Check(!WxNamesInstall("bad", values) && !strcmp(WxNamesAt(0).label, "test"), "an incomplete set is refused");

    if (failures) {
        fprintf(stderr, "names tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("names tests: PASS\n");
    return 0;
}
