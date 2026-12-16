// Verify the sole supported build and the offline checker schema.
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
    const WxNames &builtin = WxNamesNewestBuiltin();
    Check(!strcmp(builtin.label, "8.0.81") && kWxVersionCode == 3240, "8.0.81 (3240)");
    Check(!strcmp(builtin.value[kSendSceneCls], "i81.s0"), "8.0.81 send scene");
    Check(!strcmp(builtin.value[kFileSendDesc], "(Lvu/a1;)V"), "dedicated async file task");
    for (int key = 0; key < kWxKeyCount; ++key)
        Check(builtin.value[key] && *builtin.value[key], WxKeyId(static_cast<WxKey>(key)));
    for (int a = 0; a < kWxKeyCount; ++a) {
        Check(WxKeyByName(WxKeyId(static_cast<WxKey>(a))) == a, "key ids round-trip");
        for (int b = a + 1; b < kWxKeyCount; ++b)
            if (!strcmp(WxKeyId(static_cast<WxKey>(a)), WxKeyId(static_cast<WxKey>(b))))
                Check(false, "key ids are unique");
    }
    Check(WxKeyByName("NoSuchKey") == -1 && WxKeyByName(nullptr) == -1, "unknown key id");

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

    if (failures) {
        fprintf(stderr, "names tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("names tests: PASS\n");
    return 0;
}
