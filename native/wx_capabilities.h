#pragma once
#include <stddef.h>
#include "vendor/cjson/cJSON.h"

namespace satori {
const char *const *WeChatFeatures(size_t *count);
const char *const *WeChatUnsupported(size_t *count);
// Complete platform-neutral capability snapshot (methods/events/elements/actions/limits/
// platform_profile/digest/version/updated_at_ms/platform_extension). Caller owns the tree.
cJSON *WeChatCapability();
} // namespace satori
