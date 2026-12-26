#include "wx_capabilities.h"
#include "protocol.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

namespace satori {
namespace {
const char *const kFeatures[] = {
    "message.get",
    "message.list",
    "user.get",
    "friend.list",
    "guild.get",
    "guild.list",
    "guild.member.get",
    "guild.member.list",
    "guild.role.list",
    "guild.member.role.list",
    "channel.get",
    "channel.list",
    "user.channel.create",
    "upload.create",
    "message.create",
    "message.delete",
    "channel.delete",
    "guild.member.kick",
    "guild.member.role.set",
    "guild.member.role.unset",
    "login.get",
    // A WeChat group chat is the guild and its only channel: `guild.id` == `channel.id`.
    "guild.plain",
};
const char *const kUnsupported[] = {
    "message.update",    "channel.create", "channel.mute",  "guild.member.mute",    "reaction.create",
    "reaction.delete",   "reaction.clear", "reaction.list", "guild.role.create",    "guild.role.update",
    "guild.role.delete", "friend.approve", "guild.approve", "guild.member.approve",
};
const char *const kEvents[] = {
    "message-created",      "message-deleted", "guild-added",    "guild-removed",  "guild-member-added",
    "guild-member-removed", "friend-added",    "friend-removed", "friend-request", "guild-request",
    "login-added",          "login-updated",   "login-removed",
};
const char *const kElements[] = {"text", "at", "a", "br", "p", "message", "quote", "img", "video", "audio", "file"};
const char *const kActions[] = {
    "status",
    "capabilities",
    "pat",
    "at_all_quota",
    "stealth",
    "conversation.list",
    "message.search",
    "message.context",
    "contact.search",
    "guild.announcement",
    "request.list",
    "media.info",
};

cJSON *StringArray(const char *const *items, size_t count) {
    cJSON *array = cJSON_CreateArray();
    if (!array) return nullptr;
    for (size_t i = 0; i < count; ++i)
        if (!cJSON_AddItemToArray(array, cJSON_CreateString(items[i]))) {
            cJSON_Delete(array);
            return nullptr;
        }
    return array;
}

void AddCatalogEntry(cJSON *catalog, const char *name, const char *kind, bool mutating, const char *note) {
    cJSON *entry = cJSON_CreateObject();
    if (!entry) return;
    if (!cJSON_AddStringToObject(entry, "name", name) || !cJSON_AddStringToObject(entry, "kind", kind) ||
        !cJSON_AddStringToObject(entry, "params", "") || !cJSON_AddBoolToObject(entry, "mutating", mutating) ||
        !cJSON_AddItemToObject(entry, "aliases", cJSON_CreateArray()) ||
        !cJSON_AddStringToObject(entry, "note", note)) {
        cJSON_Delete(entry);
        return;
    }
    cJSON_AddItemToArray(catalog, entry);
}
} // namespace

const char *const *WeChatFeatures(size_t *count) {
    if (count) *count = sizeof(kFeatures) / sizeof(kFeatures[0]);
    return kFeatures;
}

const char *const *WeChatUnsupported(size_t *count) {
    if (count) *count = sizeof(kUnsupported) / sizeof(kUnsupported[0]);
    return kUnsupported;
}

cJSON *WeChatCapability() {
    static long long built_at = 0;
    if (!built_at) built_at = static_cast<long long>(time(nullptr)) * 1000LL;
    cJSON *cap = cJSON_CreateObject();
    if (!cap) return nullptr;
    size_t feature_count = 0, unsupported_count = 0;
    const char *const *features = WeChatFeatures(&feature_count);
    const char *const *unsupported = WeChatUnsupported(&unsupported_count);
    cJSON *methods = cJSON_CreateArray();
    if (!methods) {
        cJSON_Delete(cap);
        return nullptr;
    }
    for (size_t i = 0; i < feature_count; ++i)
        if (strcmp(features[i], "guild.plain")) cJSON_AddItemToArray(methods, cJSON_CreateString(features[i]));
    cJSON *events = StringArray(kEvents, sizeof(kEvents) / sizeof(kEvents[0]));
    cJSON *elements = StringArray(kElements, sizeof(kElements) / sizeof(kElements[0]));
    cJSON *actions = StringArray(kActions, sizeof(kActions) / sizeof(kActions[0]));
    cJSON *unsupported_array = StringArray(unsupported, unsupported_count);
    cJSON *limits = cJSON_CreateObject();
    cJSON *profile = cJSON_CreateObject();
    cJSON *extension = cJSON_CreateObject();
    cJSON *catalog = cJSON_CreateArray();
    bool ok =
        methods && events && elements && actions && unsupported_array && limits && profile && extension && catalog;
    if (ok) {
        ok = cJSON_AddNumberToObject(cap, "version", 1) &&
             cJSON_AddNumberToObject(cap, "updated_at_ms", static_cast<double>(built_at)) &&
             cJSON_AddItemToObject(cap, "methods", methods) && cJSON_AddItemToObject(cap, "events", events) &&
             cJSON_AddItemToObject(cap, "elements", elements) && cJSON_AddItemToObject(cap, "actions", actions) &&
             cJSON_AddItemToObject(cap, "unsupported", unsupported_array) &&
             cJSON_AddItemToObject(cap, "limits", limits) && cJSON_AddItemToObject(cap, "platform_profile", profile) &&
             cJSON_AddItemToObject(cap, "platform_extension", extension);
    }
    if (!ok) {
        cJSON_Delete(cap);
        if (!methods) { /* attached or leak on allocation failure */
        }
        return nullptr;
    }
    cJSON_AddNumberToObject(limits, "upload_bytes", static_cast<double>(1ull << 30));
    cJSON_AddNumberToObject(limits, "media_max_bytes", static_cast<double>(1ull << 30));
    cJSON_AddNumberToObject(limits, "inline_media_bytes", static_cast<double>(12u << 20));
    cJSON_AddNumberToObject(limits, "inline_image_bytes", static_cast<double>(8u << 20));
    cJSON_AddNumberToObject(limits, "message_elements", 8);
    cJSON_AddNumberToObject(limits, "messages_per_request", 16);
    cJSON_AddNumberToObject(limits, "images_per_message", 4);
    cJSON_AddNumberToObject(limits, "send_timeout_ms", 12000);
    cJSON_AddNumberToObject(limits, "media_ttl_ms", 300000);
    cJSON_AddNumberToObject(limits, "media_received_ttl_ms", 604800000);
    cJSON_AddBoolToObject(limits, "media_streaming", true);
    cJSON_AddBoolToObject(limits, "media_range", true);
    cJSON_AddNumberToObject(limits, "replay_events", 4096);
    cJSON_AddNumberToObject(limits, "heartbeat_ms", 20000);

    cJSON_AddStringToObject(profile, "platform", "wechat");
    cJSON_AddStringToObject(profile, "adapter", "satori-wx");
    cJSON *aliases = cJSON_CreateArray();
    if (aliases) {
        cJSON_AddItemToArray(aliases, cJSON_CreateString("wx"));
        cJSON_AddItemToArray(aliases, cJSON_CreateString("wechat"));
        cJSON_AddItemToObject(profile, "aliases", aliases);
    }
    cJSON_AddStringToObject(profile, "private_prefix", "");
    cJSON_AddStringToObject(profile, "group_prefix", "");
    cJSON_AddNullToObject(profile, "avatar_template");
    cJSON_AddStringToObject(profile, "self_chat", "filehelper");
    cJSON *official = cJSON_CreateArray();
    if (official) {
        cJSON_AddItemToArray(official, cJSON_CreateString("openim"));
        cJSON_AddItemToArray(official, cJSON_CreateString("wechat"));
        cJSON_AddItemToArray(official, cJSON_CreateString("gh_"));
        cJSON_AddItemToObject(profile, "official_prefixes", official);
    }
    cJSON_AddItemToObject(profile, "official_numeric_prefixes", cJSON_CreateArray());

    cJSON_AddBoolToObject(extension, "contract_receipt", true);
    cJSON_AddBoolToObject(extension, "media_info", true);
    cJSON_AddNumberToObject(extension, "voice_max_seconds", 60);
    cJSON_AddNumberToObject(extension, "upload_ttl_seconds", 300);
    cJSON_AddStringToObject(extension, "backend", "wechat-kernel");
    for (size_t i = 0; i < feature_count; ++i) {
        if (!strcmp(features[i], "guild.plain")) continue;
        const bool mutating = !strcmp(features[i], "message.create") || !strcmp(features[i], "message.delete") ||
                              !strcmp(features[i], "channel.delete") || !strcmp(features[i], "guild.member.kick") ||
                              !strcmp(features[i], "guild.member.role.set") ||
                              !strcmp(features[i], "guild.member.role.unset");
        AddCatalogEntry(catalog, features[i], mutating ? "write" : "read", mutating, "standard Satori method");
    }
    for (const char *action : kActions) AddCatalogEntry(catalog, action, "read", false, "WeChat adapter action");
    cJSON_AddItemToObject(extension, "catalog", catalog);

    char digest[65] = {};
    CapabilityDigest(cap, digest);
    cJSON_AddStringToObject(cap, "digest", digest);
    return cap;
}
} // namespace satori
