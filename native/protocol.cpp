#include "protocol.h"
#include "media.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace satori {
volatile int g_login_count = 0;
volatile int g_client_count = 0;
namespace {
bool g_server_ready = false;
bool g_module_enabled = true;
StateListener g_state_listener = nullptr;
pthread_mutex_t g_login_mu = PTHREAD_MUTEX_INITIALIZER;
char g_primary_id[128] = {};
char g_primary_name[128] = {};
char g_session_dir[1024] = {};
} // namespace
bool ServerReady() { return __atomic_load_n(&g_server_ready, __ATOMIC_RELAXED); }
void SetServerReady(bool ready) { __atomic_store_n(&g_server_ready, ready, __ATOMIC_RELAXED); }
bool ModuleEnabled() { return __atomic_load_n(&g_module_enabled, __ATOMIC_RELAXED); }
void SetModuleEnabled(bool enabled) { __atomic_store_n(&g_module_enabled, enabled, __ATOMIC_RELAXED); }

void SetSessionDir(const char *dir) {
    if (!dir || !*dir || strlen(dir) >= sizeof(g_session_dir)) return;
    pthread_mutex_lock(&g_login_mu);
    snprintf(g_session_dir, sizeof(g_session_dir), "%s", dir);
    pthread_mutex_unlock(&g_login_mu);
}

void SetStateListener(StateListener listener) { g_state_listener = listener; }
void NotifyStateChanged() {
    const StateListener listener = g_state_listener;
    if (listener) listener();
}
bool PrimaryLogin(char *id, size_t id_size, char *name, size_t name_size) {
    pthread_mutex_lock(&g_login_mu);
    const bool online = g_primary_id[0] != 0;
    if (id && id_size) snprintf(id, id_size, "%s", g_primary_id);
    if (name && name_size) snprintf(name, name_size, "%s", g_primary_name);
    pthread_mutex_unlock(&g_login_mu);
    return online;
}
bool Utf8(const char *data, size_t size) {
    for (size_t i = 0; i < size;) {
        uint32_t c = static_cast<unsigned char>(data[i++]);
        if (c < 128) continue;
        unsigned n;
        uint32_t min;
        if (c >= 0xc2 && c <= 0xdf) {
            n = 1;
            min = 0x80;
            c &= 31;
        } else if (c >= 0xe0 && c <= 0xef) {
            n = 2;
            min = 0x800;
            c &= 15;
        } else if (c >= 0xf0 && c <= 0xf4) {
            n = 3;
            min = 0x10000;
            c &= 7;
        } else
            return false;
        if (size - i < n) return false;
        while (n--) {
            const unsigned char next = data[i++];
            if ((next & 0xc0) != 0x80) return false;
            c = (c << 6) | (next & 63);
        }
        if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return false;
    }
    return true;
}
bool UniqueKeys(const cJSON *node) {
    for (const cJSON *child = node->child; child; child = child->next) {
        if (child->string) {
            for (const cJSON *p = node->child; p != child; p = p->next)
                if (p->string && strcmp(child->string, p->string) == 0) return false;
        }
        if (!UniqueKeys(child)) return false;
    }
    return true;
}
// cJSON intentionally accepts some non-JSON number spellings/control characters.
// Validate lexical rules first; cJSON still owns structural/Unicode-escape parsing.
bool JsonLexical(const char *data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        unsigned char ch = data[i];
        if (ch < 32 && ch != ' ' && ch != '\r' && ch != '\n' && ch != '\t') return false;
        if (ch == '"') {
            bool closed = false;
            while (++i < size) {
                ch = data[i];
                if (ch < 32) return false;
                if (ch == '"') {
                    closed = true;
                    break;
                }
                if (ch == '\\') {
                    if (++i >= size) return false;
                }
            }
            if (!closed) return false;
        } else if (ch == '-' || (ch >= '0' && ch <= '9')) {
            if (ch == '-' && ++i >= size) return false;
            if (data[i] == '0')
                ++i;
            else {
                if (data[i] < '1' || data[i] > '9') return false;
                while (i < size && data[i] >= '0' && data[i] <= '9') ++i;
            }
            if (i < size && data[i] == '.') {
                ++i;
                const size_t start = i;
                while (i < size && data[i] >= '0' && data[i] <= '9') ++i;
                if (i == start) return false;
            }
            if (i < size && (data[i] == 'e' || data[i] == 'E')) {
                ++i;
                if (i < size && (data[i] == '+' || data[i] == '-')) ++i;
                const size_t start = i;
                while (i < size && data[i] >= '0' && data[i] <= '9') ++i;
                if (i == start) return false;
            }
            if (i < size && !strchr(" ,]}\r\n\t", data[i])) return false;
            --i;
        }
    }
    return true;
}
cJSON *Json(const char *data, size_t size) {
    if (!size || memchr(data, 0, size) || !Utf8(data, size) || !JsonLexical(data, size)) return nullptr;
    // cJSON strings are NUL-terminated; disallow escaped NUL to avoid truncated keys/tokens.
    for (size_t i = 0; i + 5 < size; ++i)
        if (memcmp(data + i, "\\u0000", 6) == 0) return nullptr;
    const char *end = nullptr;
    cJSON *value = cJSON_ParseWithLengthOpts(data, size, &end, false);
    if (!value) return nullptr;
    while (end < data + size && (*end == ' ' || *end == '\r' || *end == '\n' || *end == '\t')) ++end;
    if (end != data + size || !cJSON_IsObject(value) || !UniqueKeys(value)) {
        cJSON_Delete(value);
        return nullptr;
    }
    return value;
}
// Field grammar: name:type, '?' means optional; s string, o object, b bool, n nonnegative integer.
const Method kMethods[] = {
    {"channel.get", "channel_id:s guild_id:?s", false},
    {"channel.list", "guild_id:s next:?s", false},
    {"channel.create", "guild_id:s data:o", false},
    {"channel.update", "channel_id:s data:o", false},
    {"channel.delete", "channel_id:s", false},
    {"channel.mute", "channel_id:s guild_id:?s enable:?b", false},
    {"message.create", "channel_id:s content:s referrer:?o", false},
    {"message.update", "channel_id:s message_id:s content:s", false},
    {"message.delete", "channel_id:s message_id:s", false},
    {"message.get", "channel_id:s message_id:s", false},
    {"message.list", "channel_id:s next:?s direction:?s limit:?n order:?s", false},
    {"reaction.create", "channel_id:s message_id:s emoji_id:s", false},
    {"reaction.delete", "channel_id:s message_id:s emoji_id:s user_id:?s", false},
    {"reaction.clear", "channel_id:s message_id:s emoji_id:?s", false},
    {"reaction.list", "channel_id:s message_id:s emoji_id:s next:?s", false},
    {"upload.create", "", true},
    {"guild.get", "guild_id:s", false},
    {"guild.list", "next:?s", false},
    {"guild.member.get", "guild_id:s user_id:s", false},
    {"guild.member.list", "guild_id:s next:?s", false},
    {"guild.member.kick", "guild_id:s user_id:s permanent:?b", false},
    {"guild.member.mute", "guild_id:s user_id:s duration:n reason:?s", false},
    {"guild.member.role.set", "guild_id:s user_id:s role_id:s", false},
    {"guild.member.role.unset", "guild_id:s user_id:s role_id:s", false},
    {"guild.member.role.list", "guild_id:s user_id:s next:?s", false},
    {"guild.role.list", "guild_id:s next:?s", false},
    {"guild.role.create", "guild_id:s data:o", false},
    {"guild.role.update", "guild_id:s role_id:s data:o", false},
    {"guild.role.delete", "guild_id:s role_id:s", false},
    {"login.get", "", false},
    {"user.get", "user_id:s", false},
    {"user.channel.create", "user_id:s guild_id:?s", false},
    {"friend.list", "next:?s", false},
    {"friend.delete", "user_id:s", false},
    {"friend.approve", "message_id:s approve:b comment:?s", false},
    {"guild.approve", "message_id:s approve:b comment:?s", false},
    {"guild.member.approve", "message_id:s approve:b comment:?s", false},
};
const size_t kMethodCount = sizeof(kMethods) / sizeof(kMethods[0]);
// Module-only routes. Their answers are read-only except where noted; none is a Satori
// standard method, so they stay out of login.features and out of standard_methods.
const Method kInternalMethods[] = {
    {"internal/conversation.list", "next:?s limit:?n", false},
    {"internal/message.search", "query:s channel_id:?s user_id:?s before:?n after:?n next:?s limit:?n", false},
    {"internal/message.context", "channel_id:s message_id:s before:?n after:?n", false},
    {"internal/contact.search", "query:s limit:?n", false},
    {"internal/guild.announcement", "guild_id:s", false},
    {"internal/request.list", "kind:?s limit:?n", false},
    {"internal/media.info", "uri:s", false},
};
const size_t kInternalMethodCount = sizeof(kInternalMethods) / sizeof(kInternalMethods[0]);
// Not a standard method, so outside kMethods (and login.features): the same name and answer as
// satori-qq's internal/at_all_quota, which clients ask before sending <at type="all"/>.
const Method kAtAllQuota = {"internal/at_all_quota", "channel_id:?s guild_id:?s", false};
const Method *FindMethod(const char *name) {
    for (const auto &method : kMethods)
        if (!strcmp(name, method.name)) return &method;
    return nullptr;
}
const Method *FindInternalMethod(const char *name) {
    for (const auto &method : kInternalMethods)
        if (!strcmp(name, method.name)) return &method;
    return nullptr;
}
static const cJSON *Item(const cJSON *obj, const char *name) { return cJSON_GetObjectItemCaseSensitive(obj, name); }
static bool Integer(const cJSON *obj) {
    return cJSON_IsNumber(obj) && isfinite(obj->valuedouble) && obj->valuedouble >= 0 &&
           obj->valuedouble <= 9007199254740991.0 && floor(obj->valuedouble) == obj->valuedouble;
}
bool ValidateParams(const Method &method, const cJSON *body) {
    if (!cJSON_IsObject(body)) return false;
    for (const char *p = method.fields; *p;) {
        char name[64];
        size_t i = 0;
        while (*p && *p != ':' && i + 1 < sizeof(name)) name[i++] = *p++;
        name[i] = 0;
        if (*p++ != ':') return false;
        bool optional = *p == '?';
        if (optional) ++p;
        const char type = *p++;
        if (*p == ' ') ++p;
        const cJSON *value = Item(body, name);
        if (!value || cJSON_IsNull(value)) {
            if (optional) continue;
            return false;
        }
        if ((type == 's' && !cJSON_IsString(value)) || (type == 'o' && !cJSON_IsObject(value)) ||
            (type == 'b' && !cJSON_IsBool(value)) || (type == 'n' && !Integer(value)))
            return false;
        if (!strcmp(name, "direction") && strcmp(value->valuestring, "before") && strcmp(value->valuestring, "after") &&
            strcmp(value->valuestring, "around"))
            return false;
        if (!strcmp(name, "order") && strcmp(value->valuestring, "asc") && strcmp(value->valuestring, "desc"))
            return false;
        if (!strcmp(name, "limit") && value->valuedouble == 0) return false;
    }
    return true;
}
bool EscapeText(const char *text, char *out, size_t capacity) {
    if (!capacity) return false;
    size_t used = 0;
    for (; *text; ++text) {
        const char *replacement = *text == '&' ? "&amp;" : *text == '<' ? "&lt;" : *text == '>' ? "&gt;" : nullptr;
        const size_t n = replacement ? strlen(replacement) : 1;
        if (n >= capacity - used) return false;
        memcpy(out + used, replacement ? replacement : text, n);
        used += n;
    }
    if (!capacity) return false;
    out[used] = 0;
    return true;
}

namespace {
bool TagChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
           c == ':';
}
// Finds `name` inside a tag body [begin,end); writes its unquoted value into out.
bool Attribute(const char *begin, const char *end, const char *name, char *out, size_t capacity) {
    const size_t want = strlen(name);
    const char *p = begin;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '/' || *p == '\n' || *p == '\r')) ++p;
        const char *key = p;
        while (p < end && TagChar(*p)) ++p;
        const size_t key_size = static_cast<size_t>(p - key);
        const char *after_key = p;
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        if (p >= end || *p != '=') {
            // A bare attribute (`forward`): the next token is an attribute of its own, not part of this one.
            p = after_key;
            if (!key_size && p < end) ++p; // a stray character: step over it
            continue;
        }
        ++p;
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        const char *value = p;
        size_t value_size = 0;
        if (p < end && (*p == '"' || *p == '\'')) {
            const char delimiter = *p++;
            value = p;
            while (p < end && *p != delimiter) ++p;
            value_size = static_cast<size_t>(p - value);
            if (p < end) ++p;
        } else {
            while (p < end && *p != ' ' && *p != '\t' && *p != '/') ++p;
            value_size = static_cast<size_t>(p - value);
        }
        if (key_size == want && !strncasecmp(key, name, want)) {
            if (value_size >= capacity) value_size = capacity - 1;
            memcpy(out, value, value_size);
            out[value_size] = 0;
            return true;
        }
    }
    return false;
}
// A boolean attribute the way Satori writes it: bare (`forward`) or with a value (`forward="true"`);
// the value "false" turns it off. Only attribute names count, never text inside a value.
bool Flag(const char *begin, const char *end, const char *name) {
    const size_t want = strlen(name);
    const char *p = begin;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '/' || *p == '\n' || *p == '\r')) ++p;
        const char *key = p;
        while (p < end && TagChar(*p)) ++p;
        const size_t key_size = static_cast<size_t>(p - key);
        if (!key_size) {
            if (p < end) ++p;
            continue;
        }
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        const char *value = p;
        size_t value_size = 0;
        bool has_value = false;
        if (p < end && *p == '=') {
            has_value = true;
            ++p;
            while (p < end && (*p == ' ' || *p == '\t')) ++p;
            if (p < end && (*p == '"' || *p == '\'')) {
                const char delimiter = *p++;
                value = p;
                while (p < end && *p != delimiter) ++p;
                value_size = static_cast<size_t>(p - value);
                if (p < end) ++p;
            } else {
                value = p;
                while (p < end && *p != ' ' && *p != '\t' && *p != '/') ++p;
                value_size = static_cast<size_t>(p - value);
            }
        }
        if (key_size == want && !strncasecmp(key, name, want))
            return !(has_value && value_size == 5 && !strncasecmp(value, "false", 5));
    }
    return false;
}
} // namespace

namespace {
// Replaces the five predefined entities inside an attribute value, in place.
void DecodeEntities(char *text) {
    static const struct {
        const char *name;
        char value;
    } entities[] = {
        {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}, {"&apos;", '\''}, {"&amp;", '&'},
    };
    char *out = text;
    for (const char *p = text; *p;) {
        bool matched = false;
        if (*p == '&') {
            for (const auto &entity : entities) {
                const size_t n = strlen(entity.name);
                if (!strncmp(p, entity.name, n)) {
                    *out++ = entity.value;
                    p += n;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) *out++ = *p++;
    }
    *out = 0;
}
} // namespace

size_t PlainText(const char *content, char *out, size_t capacity) {
    return OutgoingText(content, out, capacity, nullptr, 0, nullptr, nullptr, nullptr);
}

size_t OutgoingText(const char *content, char *out, size_t capacity, OutgoingMention *mentions, size_t max_mentions,
                    size_t *mention_count, MentionNamer namer, void *context) {
    if (mention_count) *mention_count = 0;
    if (!out || capacity == 0) return 0;
    size_t used = 0;
    // Quote, emoji and media only carry ids, so writing them out would leak numbers into the
    // chat. <br/> is the one tag that means something to a text-only client; a mention becomes
    // WeChat's own "@name" + U+2005 (and its id goes in the mention list); a link keeps its
    // target after the words.
    auto keep = [&](char c) {
        if (used + 1 < capacity) out[used++] = c;
    };
    auto keep_text = [&](const char *text) {
        for (; *text; ++text) keep(*text);
    };
    char href[512] = {};
    size_t link_start = 0;
    for (const char *p = content; p && *p;) {
        if (*p == '<') {
            const char *q = p + 1;
            char quote = 0;
            for (; *q; ++q) {
                if (quote) {
                    if (*q == quote) quote = 0;
                    continue;
                }
                if (*q == '"' || *q == '\'') {
                    quote = *q;
                    continue;
                }
                if (*q == '>') break;
            }
            if (!*q) break; // Unterminated tag: nothing trustworthy follows.
            const char *name = p + 1;
            const bool closing = *name == '/';
            if (closing) ++name;
            const char *end = name;
            while (end < q && ((*end >= 'a' && *end <= 'z') || (*end >= 'A' && *end <= 'Z') ||
                               (*end >= '0' && *end <= '9') || *end == '-' || *end == '_' || *end == ':'))
                ++end;
            const size_t name_size = static_cast<size_t>(end - name);
            if (!closing && name_size == 2 && (name[0] == 'b' || name[0] == 'B') && (name[1] == 'r' || name[1] == 'R'))
                keep('\n');
            // <p> keeps a line break between itself and whatever sits next to it.
            if (name_size == 1 && (name[0] == 'p' || name[0] == 'P') && used > 0 && out[used - 1] != '\n') keep('\n');
            if (!closing && name_size == 2 && !strncasecmp(name, "at", 2) && mentions && mention_count &&
                *mention_count < max_mentions) {
                char id[96] = {}, mention_name[96] = {}, type[16] = {};
                Attribute(end, q, "id", id, sizeof(id));
                Attribute(end, q, "name", mention_name, sizeof(mention_name));
                Attribute(end, q, "type", type, sizeof(type));
                DecodeEntities(id);
                DecodeEntities(mention_name);
                if (!strcasecmp(type, "all")) {
                    snprintf(id, sizeof(id), "notify@all");
                    snprintf(mention_name, sizeof(mention_name), "所有人");
                } else if (*type) {
                    id[0] = 0; // "here" and other audiences have no WeChat equivalent
                }
                if (*id) {
                    if (!*mention_name && namer) namer(context, id, mention_name, sizeof(mention_name));
                    if (!*mention_name) snprintf(mention_name, sizeof(mention_name), "%s", id);
                    keep('@');
                    keep_text(mention_name);
                    keep_text("\xE2\x80\x85");
                    OutgoingMention &mention = mentions[(*mention_count)++];
                    snprintf(mention.id, sizeof(mention.id), "%s", id);
                    snprintf(mention.name, sizeof(mention.name), "%s", mention_name);
                }
            }
            if (!closing && name_size == 1 && (name[0] == 'a' || name[0] == 'A')) {
                href[0] = 0;
                Attribute(end, q, "href", href, sizeof(href));
                DecodeEntities(href);
                link_start = used;
            } else if (closing && name_size == 1 && (name[0] == 'a' || name[0] == 'A') && *href) {
                // "words (https://target)" unless the words already are the target.
                const bool same = used >= link_start && used - link_start == strlen(href) &&
                                  !strncmp(out + link_start, href, used - link_start);
                if (!same) {
                    keep_text(" (");
                    keep_text(href);
                    keep(')');
                }
                href[0] = 0;
            }
            p = q + 1;
            continue;
        }
        if (*p == '&') {
            static const struct {
                const char *name;
                char value;
            } entities[] = {
                {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}, {"&apos;", '\''}, {"&amp;", '&'},
            };
            bool matched = false;
            for (const auto &entity : entities) {
                const size_t n = strlen(entity.name);
                if (!strncmp(p, entity.name, n)) {
                    keep(entity.value);
                    p += n;
                    matched = true;
                    break;
                }
            }
            if (matched) continue;
        }
        keep(*p++);
    }
    out[used] = 0;
    return used;
}

size_t ImageSources(const char *content, char (*out)[kImageSrcMax], size_t max) {
    if (!out || !max) return 0;
    size_t count = 0;
    for (const char *p = content ? content : ""; *p && count < max;) {
        if (*p != '<') {
            ++p;
            continue;
        }
        const char *q = p + 1;
        char quote = 0;
        for (; *q; ++q) {
            if (quote) {
                if (*q == quote) quote = 0;
                continue;
            }
            if (*q == '"' || *q == '\'') {
                quote = *q;
                continue;
            }
            if (*q == '>') break;
        }
        if (!*q) break; // Unterminated tag: nothing trustworthy follows.
        const char *name = p + 1;
        const bool closing = *name == '/';
        if (closing) ++name;
        const char *name_end = name;
        while (name_end < q && TagChar(*name_end)) ++name_end;
        if (!closing && name_end - name == 3 && !strncasecmp(name, "img", 3)) {
            char source[kImageSrcMax];
            if (Attribute(name_end, q, "src", source, sizeof(source)) && *source) {
                memcpy(out[count], source, strlen(source) + 1);
                ++count;
            }
        }
        p = q + 1;
    }
    return count;
}
size_t ImageSpans(const char *content, ImageSpan *out, size_t max) {
    if (!out || !max) return 0;
    size_t count = 0;
    for (const char *p = content ? content : ""; *p && count < max;) {
        if (*p != '<') {
            ++p;
            continue;
        }
        const char *q = p + 1;
        char quote = 0;
        for (; *q; ++q) {
            if (quote) {
                if (*q == quote) quote = 0;
                continue;
            }
            if (*q == '"' || *q == '\'') {
                quote = *q;
                continue;
            }
            if (*q == '>') break;
        }
        if (!*q) break; // Unterminated tag: nothing trustworthy follows.
        const char *name = p + 1;
        const bool closing = *name == '/';
        if (closing) ++name;
        const char *name_end = name;
        while (name_end < q && TagChar(*name_end)) ++name_end;
        if (!closing && name_end - name == 3 && !strncasecmp(name, "img", 3)) {
            out[count].begin = static_cast<size_t>(p - content);
            out[count].end = static_cast<size_t>(q + 1 - content);
            ++count;
        }
        p = q + 1;
    }
    return count;
}

bool FirstTag(const char *content, const char *name, ImageSpan *out) {
    if (!content || !name || !out) return false;
    const size_t wanted = strlen(name);
    for (const char *p = content; *p;) {
        if (*p != '<') {
            ++p;
            continue;
        }
        const char *q = p + 1;
        char quote = 0;
        for (; *q; ++q) {
            if (quote) {
                if (*q == quote) quote = 0;
                continue;
            }
            if (*q == '"' || *q == '\'') {
                quote = *q;
                continue;
            }
            if (*q == '>') break;
        }
        if (!*q) return false;
        const char *tag = p + 1;
        const char *tag_end = tag;
        while (tag_end < q && TagChar(*tag_end)) ++tag_end;
        if (*tag != '/' && static_cast<size_t>(tag_end - tag) == wanted && !strncasecmp(tag, name, wanted)) {
            out->begin = static_cast<size_t>(p - content);
            out->end = static_cast<size_t>(q + 1 - content);
            return true;
        }
        p = q + 1;
    }
    return false;
}

size_t MediaSpans(const char *content, MediaSpan *out, size_t max) {
    if (!out || !max) return 0;
    size_t count = 0;
    for (const char *p = content ? content : ""; *p && count < max;) {
        if (*p != '<') {
            ++p;
            continue;
        }
        const char *q = p + 1;
        char quote = 0;
        for (; *q; ++q) {
            if (quote) {
                if (*q == quote) quote = 0;
                continue;
            }
            if (*q == '"' || *q == '\'') {
                quote = *q;
                continue;
            }
            if (*q == '>') break;
        }
        if (!*q) break; // Unterminated tag: nothing trustworthy follows.
        const char *name = p + 1;
        const bool closing = *name == '/';
        if (closing) ++name;
        const char *name_end = name;
        while (name_end < q && TagChar(*name_end)) ++name_end;
        const size_t length = static_cast<size_t>(name_end - name);
        char kind = 0;
        if (!closing) {
            if (length == 3 && !strncasecmp(name, "img", 3))
                kind = 'i';
            else if (length == 5 && !strncasecmp(name, "audio", 5))
                kind = 'a';
            else if (length == 5 && !strncasecmp(name, "video", 5))
                kind = 'v';
            else if (length == 4 && !strncasecmp(name, "file", 4))
                kind = 'f';
        }
        if (kind) {
            out[count].begin = static_cast<size_t>(p - content);
            out[count].end = static_cast<size_t>(q + 1 - content);
            out[count].kind = kind;
            ++count;
        }
        p = q + 1;
    }
    return count;
}

namespace {
// One tag starting at `p` (which points at '<'): where it ends, its element name span, and whether it
// closes an element, is self-closing or opens one. False for an unterminated tag.
struct Tag {
    const char *end;
    const char *name;
    size_t length;
    bool closing, self_closing;
};
bool ReadTag(const char *p, Tag *tag) {
    const char *q = p + 1;
    char quote = 0;
    for (; *q; ++q) {
        if (quote) {
            if (*q == quote) quote = 0;
            continue;
        }
        if (*q == '"' || *q == '\'') {
            quote = *q;
            continue;
        }
        if (*q == '>') break;
    }
    if (!*q) return false;
    tag->end = q;
    tag->closing = p[1] == '/';
    tag->name = p + 1 + (tag->closing ? 1 : 0);
    const char *name_end = tag->name;
    while (name_end < q && TagChar(*name_end)) ++name_end;
    tag->length = static_cast<size_t>(name_end - tag->name);
    tag->self_closing = !tag->closing && q > p + 1 && q[-1] == '/';
    return true;
}
bool IsMessageTag(const Tag &tag) { return tag.length == 7 && !strncasecmp(tag.name, "message", 7); }

// The end of the element opened by `opening` (a non-self-closing <message>): just past the </message>
// that balances it, or the end of the content when it is never closed. `inner_end` (optional) gets
// where that closing tag starts (the end of the content when there is none).
const char *ElementEnd(const Tag &opening, const char **inner_end) {
    int depth = 1;
    const char *p = opening.end + 1;
    while (*p) {
        if (*p != '<') {
            ++p;
            continue;
        }
        Tag tag;
        if (!ReadTag(p, &tag)) break;
        if (IsMessageTag(tag) && !tag.self_closing) {
            if (tag.closing) {
                if (--depth == 0) {
                    if (inner_end) *inner_end = p;
                    return tag.end + 1;
                }
            } else {
                ++depth;
            }
        }
        p = tag.end + 1;
    }
    p += strlen(p);
    if (inner_end) *inner_end = p;
    return p;
}
} // namespace

size_t MessageParts(const char *content, MessagePart *out, size_t max) {
    if (!out || !max) return 0;
    if (!content) content = "";
    const size_t total = strlen(content);
    size_t count = 0, cursor = 0;
    auto flush = [&](size_t stop) {
        if (stop > cursor && count < max) {
            out[count].begin = cursor;
            out[count].end = stop;
            out[count].kind = 0;
            ++count;
        }
    };
    for (const char *p = content; *p;) {
        if (*p != '<') {
            ++p;
            continue;
        }
        Tag tag;
        if (!ReadTag(p, &tag)) break; // Unterminated tag: nothing trustworthy follows.
        if (IsMessageTag(tag)) {
            flush(static_cast<size_t>(p - content));
            const bool forward = !tag.closing && Flag(tag.name + tag.length, tag.end, "forward");
            const char *after = tag.end + 1;
            if (forward) {
                // A forward is a part of its own: the whole element, however deeply it nests other <message>s.
                if (!tag.self_closing) after = ElementEnd(tag, nullptr);
                if (count < max) {
                    out[count].begin = static_cast<size_t>(p - content);
                    out[count].end = static_cast<size_t>(after - content);
                    out[count].kind = tag.self_closing ? 'r' : 'm';
                    ++count;
                }
            }
            cursor = static_cast<size_t>(after - content);
            p = after;
            continue;
        }
        p = tag.end + 1;
    }
    flush(total);
    return count;
}

size_t ForwardChildren(const char *content, size_t begin, size_t end, ForwardChild *out, size_t max) {
    if (!content || !out || !max || end <= begin) return 0;
    Tag root;
    if (!ReadTag(content + begin, &root) || !IsMessageTag(root) || root.closing || root.self_closing) return 0;
    const char *stop = content + end;
    size_t count = 0;
    for (const char *p = root.end + 1; p < stop && *p;) {
        if (*p != '<') {
            ++p;
            continue;
        }
        Tag tag;
        if (!ReadTag(p, &tag) || tag.end >= stop) break;
        if (!IsMessageTag(tag) || tag.closing) {
            p = tag.end + 1;
            continue;
        }
        const char *after = tag.end + 1;
        const char *inner_end = after;
        if (!tag.self_closing) after = ElementEnd(tag, &inner_end);
        if (after > stop) after = stop;
        if (inner_end > after) inner_end = after;
        if (count < max) {
            ForwardChild &child = out[count];
            child.begin = static_cast<size_t>(p - content);
            child.end = static_cast<size_t>(after - content);
            child.inner_begin = static_cast<size_t>(tag.end + 1 - content);
            child.inner_end = static_cast<size_t>(inner_end - content);
            child.self_closing = tag.self_closing;
            ++count;
        }
        p = after;
    }
    return count;
}

bool TagAttribute(const char *content, const ImageSpan &tag, const char *name, char *out, size_t capacity) {
    if (!content || !out || !capacity || tag.end <= tag.begin + 2) return false;
    const char *begin = content + tag.begin + 1;
    const char *end = content + tag.end - 1;        // the closing '>'
    while (begin < end && TagChar(*begin)) ++begin; // skip the element name
    if (!Attribute(begin, end, name, out, capacity)) return false;
    DecodeEntities(out);
    return true;
}

long Base64Decode(const char *in, size_t size, unsigned char *out, size_t capacity) {
    size_t used = 0;
    unsigned accumulator = 0;
    int bits = 0;
    for (size_t i = 0; i < size; ++i) {
        const char c = in[i];
        int value;
        if (c >= 'A' && c <= 'Z')
            value = c - 'A';
        else if (c >= 'a' && c <= 'z')
            value = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            value = c - '0' + 52;
        else if (c == '+' || c == '-')
            value = 62; // '-' and '_' for the URL-safe alphabet
        else if (c == '/' || c == '_')
            value = 63;
        else if (c == '=' || c == ' ' || c == '\n' || c == '\r' || c == '\t')
            continue;
        else
            return -1;
        accumulator = (accumulator << 6) | static_cast<unsigned>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (used >= capacity) return -1;
            out[used++] = static_cast<unsigned char>((accumulator >> bits) & 0xFF);
        }
    }
    return static_cast<long>(used);
}

struct EventBus {
    pthread_mutex_t mutex;
    int fd;
    unsigned head, count;
    size_t bytes;
    struct {
        bool meta;
        size_t size;
        char *json;
    } entries[256];
};
constexpr size_t kBusBytes = 4u << 20;
EventBus *CreateBus() {
    auto *bus = static_cast<EventBus *>(calloc(1, sizeof(EventBus)));
    if (!bus) return nullptr;
    bus->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (bus->fd < 0) {
        free(bus);
        return nullptr;
    }
    if (pthread_mutex_init(&bus->mutex, nullptr)) {
        close(bus->fd);
        free(bus);
        return nullptr;
    }
    return bus;
}
void DestroyBus(EventBus *bus) {
    if (!bus) return;
    for (unsigned i = 0; i < bus->count; ++i) free(bus->entries[(bus->head + i) % 32].json);
    close(bus->fd);
    pthread_mutex_destroy(&bus->mutex);
    free(bus);
}
int BusFd(EventBus *bus) { return bus ? bus->fd : -1; }
bool Publish(EventBus *bus, const char *json, bool meta) {
    if (!bus || !json) return false;
    const size_t size = strlen(json);
    if (size >= kEventSize) return false;
    // Copy before taking the lock so a slow allocator never stalls the consumer.
    char *copy = static_cast<char *>(malloc(size + 1));
    if (!copy) return false;
    memcpy(copy, json, size + 1);
    pthread_mutex_lock(&bus->mutex);
    if (bus->count == sizeof(bus->entries) / sizeof(bus->entries[0]) || bus->bytes + size > kBusBytes) {
        pthread_mutex_unlock(&bus->mutex);
        free(copy);
        return false;
    }
    auto &entry = bus->entries[(bus->head + bus->count++) % (sizeof(bus->entries) / sizeof(bus->entries[0]))];
    entry.meta = meta;
    entry.size = size;
    entry.json = copy;
    bus->bytes += size;
    pthread_mutex_unlock(&bus->mutex);
    uint64_t one = 1;
    while (write(bus->fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    return true;
}
void DrainWake(EventBus *bus) {
    if (!bus) return;
    uint64_t value;
    while (read(bus->fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
}
char *Take(EventBus *bus, bool *meta) {
    if (!bus) return nullptr;
    char *json = nullptr;
    pthread_mutex_lock(&bus->mutex);
    if (bus->count != 0) {
        auto &entry = bus->entries[bus->head];
        json = entry.json;
        *meta = entry.meta;
        bus->bytes -= entry.size;
        entry.json = nullptr;
        entry.size = 0;
        bus->head = (bus->head + 1) % (sizeof(bus->entries) / sizeof(bus->entries[0]));
        --bus->count;
    }
    pthread_mutex_unlock(&bus->mutex);
    return json;
}
struct Hub {
    cJSON *meta;
    char session_id[40];
    // Persistent monotonic session epoch; `epoch` remains the disjoint sequence floor used
    // by the replay history cursor.
    uint32_t session_epoch;
    uint64_t epoch, latest, floor, lost_through;
    unsigned head, count;
    size_t bytes;
    struct {
        uint64_t sn;
        bool login_event;
        char *json;
    } history[kHistory];
};
Hub *CreateHub() {
    auto *hub = static_cast<Hub *>(calloc(1, sizeof(Hub)));
    if (!hub) return nullptr;
    hub->meta = cJSON_Parse("{\"logins\":[],\"proxy_urls\":[]}");
    if (!hub->meta) {
        free(hub);
        return nullptr;
    }
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t previous = 0;
    char dir[1024] = {};
    pthread_mutex_lock(&g_login_mu);
    snprintf(dir, sizeof(dir), "%s", g_session_dir);
    pthread_mutex_unlock(&g_login_mu);
    if (*dir) {
        char path[1200];
        snprintf(path, sizeof(path), "%s/session-epoch", dir);
        FILE *file = fopen(path, "r");
        if (file) {
            unsigned long value = 0;
            if (fscanf(file, "%lu", &value) == 1 && value <= 0xffffffffUL) previous = static_cast<uint32_t>(value);
            fclose(file);
        }
    }
    uint32_t wall = static_cast<uint32_t>(ts.tv_sec);
    if (!wall) wall = 1;
    hub->session_epoch = previous >= wall ? previous + 1 : wall;
    if (!hub->session_epoch) hub->session_epoch = 1;
    if (*dir) {
        char path[1200], tmp[1240];
        snprintf(path, sizeof(path), "%s/session-epoch", dir);
        snprintf(tmp, sizeof(tmp), "%s/.session-epoch-%d", dir, static_cast<int>(getpid()));
        FILE *file = fopen(tmp, "w");
        if (file) {
            fprintf(file, "%u\n", hub->session_epoch);
            fclose(file);
            chmod(tmp, 0600);
            rename(tmp, path);
        }
    }
    unsigned char random[16] = {};
    const int rfd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (rfd >= 0) {
        ssize_t got = 0;
        while (got < 16) {
            const ssize_t n = read(rfd, random + got, 16 - static_cast<size_t>(got));
            if (n <= 0) break;
            got += n;
        }
        close(rfd);
    }
    static unsigned counter = 0;
    if (!random[0]) {
        uint64_t fallback =
            (static_cast<uint64_t>(getpid()) << 32) ^ (static_cast<uint64_t>(ts.tv_nsec) << 8) ^ (++counter);
        for (int i = 0; i < 16; ++i) random[i] = static_cast<unsigned char>(fallback >> ((i % 8) * 8));
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        hub->session_id[i * 2] = hex[random[i] >> 4];
        hub->session_id[i * 2 + 1] = hex[random[i] & 15];
    }
    hub->session_id[32] = 0;
    // Disjoint practical sequence ranges across process restarts.
    hub->epoch = static_cast<uint64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
    hub->latest = hub->floor = hub->lost_through = hub->epoch;
    return hub;
}
void DestroyHub(Hub *hub) {
    if (!hub) return;
    for (unsigned i = 0; i < hub->count; ++i) free(hub->history[(hub->head + i) % kHistory].json);
    cJSON_Delete(hub->meta);
    free(hub);
}
const cJSON *Meta(Hub *hub) { return hub->meta; }
const char *SessionId(Hub *hub) { return hub ? hub->session_id : ""; }
uint32_t SessionEpoch(Hub *hub) { return hub ? hub->session_epoch : 0; }

cJSON *ReadyBody(Hub *hub, const cJSON *capabilities, bool has_resume, bool resume_accepted, uint64_t resume_after) {
    cJSON *body = cJSON_Duplicate(hub->meta, true);
    if (!body) return nullptr;
    cJSON *payload = cJSON_CreateObject();
    cJSON *contract_session = cJSON_CreateObject();
    cJSON *resume = cJSON_CreateObject();
    cJSON *extension = cJSON_CreateObject();
    if (!payload || !contract_session || !resume || !extension) {
        cJSON_Delete(body);
        cJSON_Delete(payload);
        cJSON_Delete(contract_session);
        cJSON_Delete(resume);
        cJSON_Delete(extension);
        return nullptr;
    }
    const cJSON *logins = Item(body, "logins");
    const char *reason = !has_resume ? "fresh" : (resume_accepted ? "" : "session_or_gap");
    bool ok = cJSON_AddStringToObject(body, "contract", "satori-link/v1") &&
              cJSON_AddStringToObject(body, "kind", "ready") && cJSON_AddStringToObject(body, "layer", "standard") &&
              cJSON_AddNumberToObject(contract_session, "epoch", static_cast<double>(hub->session_epoch)) &&
              cJSON_AddStringToObject(contract_session, "id", hub->session_id) &&
              cJSON_AddItemToObject(body, "session", contract_session) &&
              cJSON_AddNumberToObject(body, "sequence", static_cast<double>(hub->latest)) &&
              cJSON_AddNumberToObject(body, "timestamp_ms", static_cast<double>(hub->epoch)) &&
              cJSON_AddBoolToObject(payload, "ready", true) && logins &&
              cJSON_AddItemToObject(payload, "logins", cJSON_Duplicate(logins, true)) &&
              cJSON_AddItemToObject(payload, "capabilities",
                                    capabilities && cJSON_IsObject(capabilities) ? cJSON_Duplicate(capabilities, true)
                                                                                 : cJSON_CreateObject()) &&
              cJSON_AddBoolToObject(resume, "accepted", has_resume && resume_accepted) &&
              cJSON_AddNumberToObject(resume, "after_sequence", static_cast<double>(has_resume ? resume_after : 0)) &&
              ((!reason || !*reason) || cJSON_AddStringToObject(resume, "reason", reason)) &&
              cJSON_AddItemToObject(payload, "resume", resume) && cJSON_AddItemToObject(body, "payload", payload) &&
              capabilities && cJSON_AddItemToObject(body, "capabilities", cJSON_Duplicate(capabilities, true));
    if (ok) {
        cJSON_AddStringToObject(extension, "session_id", hub->session_id);
        cJSON_AddNumberToObject(extension, "sn", static_cast<double>(hub->latest));
        cJSON_AddNumberToObject(extension, "epoch", static_cast<double>(hub->session_epoch));
        cJSON_AddItemToObject(body, "platform_extension", extension);
    }
    if (!ok) {
        if (payload->string == nullptr && body->child != nullptr) {
            // payload may already have been attached; delete only if detached.
        }
        // cJSON ownership is transferred once added; deleting body frees attached children.
        cJSON_Delete(body);
        return nullptr;
    }
    return body;
}
const cJSON *FindLogin(Hub *hub, const char *platform, const char *user) {
    for (const cJSON *p = Item(hub->meta, "logins")->child; p; p = p->next) {
        const cJSON *pf = Item(p, "platform"), *id = Item(Item(p, "user"), "id");
        if (cJSON_IsString(pf) && cJSON_IsString(id) && !strcmp(pf->valuestring, platform) &&
            !strcmp(id->valuestring, user))
            return p;
    }
    return nullptr;
}
uint64_t Latest(Hub *hub) { return hub->latest; }
unsigned HistorySize(Hub *hub) { return hub ? hub->count : 0; }
bool CanResume(Hub *hub, uint64_t sn) {
    return sn == 0 ? hub->floor == hub->epoch : sn >= hub->floor && sn <= hub->latest;
}
bool CanDeliver(Hub *hub, uint64_t cursor, uint64_t replay_until) {
    return CanResume(hub, cursor) && (cursor >= hub->lost_through || replay_until >= hub->lost_through);
}
const char *NextEvent(Hub *hub, uint64_t *cursor, uint64_t replay_until) {
    // The ring is ordered by sn. Binary search for the first entry after the client's cursor;
    // the old linear scan was O(n) per event and O(n²) for a full replay.
    unsigned lo = 0, hi = hub->count;
    while (lo < hi) {
        const unsigned mid = lo + (hi - lo) / 2;
        const auto &event = hub->history[(hub->head + mid) % kHistory];
        if (event.sn <= *cursor)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (unsigned i = lo; i < hub->count; ++i) {
        const auto &event = hub->history[(hub->head + i) % kHistory];
        if (event.sn <= *cursor) continue;
        *cursor = event.sn;
        if (!event.login_event || event.sn > replay_until) return event.json;
    }
    *cursor = hub->latest;
    return nullptr;
}
char *Envelope(int op, const cJSON *body) {
    cJSON *root = cJSON_CreateObject();
    cJSON *copy = cJSON_Duplicate(body, true);
    if (!root || !copy) {
        cJSON_Delete(root);
        cJSON_Delete(copy);
        return nullptr;
    }
    if (!cJSON_AddNumberToObject(root, "op", op) || !cJSON_AddItemToObject(root, "body", copy)) {
        cJSON_Delete(copy);
        cJSON_Delete(root);
        return nullptr;
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return text;
}
namespace {
struct CanonicalBuffer {
    char *data = nullptr;
    size_t len = 0;
    size_t cap = 0;
    bool reserve(size_t extra) {
        if (len + extra + 1 <= cap) return true;
        size_t capacity = cap ? cap : 1024;
        while (capacity < len + extra + 1) capacity *= 2;
        char *grown = static_cast<char *>(realloc(data, capacity));
        if (!grown) return false;
        data = grown;
        cap = capacity;
        return true;
    }
    void append(const char *text, size_t size) {
        if (!reserve(size)) return;
        memcpy(data + len, text, size);
        len += size;
        data[len] = 0;
    }
    void append(const char *text) { append(text, strlen(text)); }
    void push(char ch) {
        if (!reserve(1)) return;
        data[len++] = ch;
        data[len] = 0;
    }
};
void CanonicalAppendString(CanonicalBuffer *out, const char *text) {
    out->push('"');
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(text ? text : ""); *p; ++p) {
        switch (*p) {
            case '"': out->append("\\\""); break;
            case '\\': out->append("\\\\"); break;
            case '\b': out->append("\\b"); break;
            case '\f': out->append("\\f"); break;
            case '\n': out->append("\\n"); break;
            case '\r': out->append("\\r"); break;
            case '\t': out->append("\\t"); break;
            default:
                if (*p < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", *p);
                    out->append(buf);
                } else {
                    out->push(static_cast<char>(*p));
                }
        }
    }
    out->push('"');
}
int CompareFields(const void *left, const void *right) {
    const cJSON *a = *static_cast<const cJSON *const *>(left);
    const cJSON *b = *static_cast<const cJSON *const *>(right);
    return strcmp(a->string ? a->string : "", b->string ? b->string : "");
}
void CanonicalAppend(CanonicalBuffer *out, const cJSON *node, bool skip_digest) {
    if (!node) {
        out->append("null");
        return;
    }
    if (cJSON_IsObject(node)) {
        size_t count = 0;
        for (const cJSON *child = node->child; child; child = child->next) ++count;
        const cJSON **fields = count ? static_cast<const cJSON **>(malloc(count * sizeof(*fields))) : nullptr;
        size_t used = 0;
        for (const cJSON *child = node->child; child; child = child->next) {
            if (skip_digest && child->string && !strcmp(child->string, "digest")) continue;
            if (fields) fields[used++] = child;
        }
        if (used > 1) qsort(fields, used, sizeof(*fields), CompareFields);
        out->push('{');
        for (size_t i = 0; i < used; ++i) {
            if (i) out->push(',');
            CanonicalAppendString(out, fields[i]->string ? fields[i]->string : "");
            out->push(':');
            CanonicalAppend(out, fields[i], false);
        }
        out->push('}');
        free(fields);
    } else if (cJSON_IsArray(node)) {
        out->push('[');
        bool first = true;
        for (const cJSON *child = node->child; child; child = child->next) {
            if (!first) out->push(',');
            first = false;
            CanonicalAppend(out, child, false);
        }
        out->push(']');
    } else if (cJSON_IsString(node)) {
        CanonicalAppendString(out, node->valuestring);
    } else if (cJSON_IsBool(node)) {
        out->append(cJSON_IsTrue(node) ? "true" : "false");
    } else if (cJSON_IsNull(node)) {
        out->append("null");
    } else if (cJSON_IsNumber(node)) {
        const double value = node->valuedouble;
        if (isfinite(value) && floor(value) == value && fabs(value) <= 9007199254740991.0) {
            char buf[40];
            snprintf(buf, sizeof(buf), "%.0f", value);
            out->append(buf);
        } else {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", value);
            out->append(buf);
        }
    } else {
        out->append("null");
    }
}
} // namespace

void CapabilityDigest(const cJSON *value, char out[65]) {
    if (!out) return;
    out[0] = 0;
    if (!value || !cJSON_IsObject(value)) return;
    CanonicalBuffer canonical;
    CanonicalAppend(&canonical, value, true);
    if (canonical.data) Sha256Hex(canonical.data, canonical.len, out);
    free(canonical.data);
}

char *EnvelopeBody(const char *signal) {
    if (!signal) return nullptr;
    cJSON *root = cJSON_Parse(signal);
    if (!root) return nullptr;
    const cJSON *body = Item(root, "body");
    char *text = body ? cJSON_PrintUnformatted(body) : nullptr;
    cJSON_Delete(root);
    return text;
}
static bool StringArray(const cJSON *value) {
    if (!cJSON_IsArray(value)) return false;
    for (const cJSON *p = value->child; p; p = p->next)
        if (!cJSON_IsString(p)) return false;
    return true;
}
char *Apply(Hub *hub, const char *json, bool meta) {
    cJSON *body = Json(json, strlen(json));
    if (!body) return nullptr;
    char *signal = nullptr;
    if (meta) {
        const cJSON *urls = Item(body, "proxy_urls");
        // Only resource proxies actually served by this adapter may be advertised.
        if (StringArray(urls) && !urls->child) {
            cJSON_DeleteItemFromObjectCaseSensitive(body, "logins");
            signal = Envelope(5, body);
            if (signal) cJSON_ReplaceItemInObjectCaseSensitive(hub->meta, "proxy_urls", cJSON_Duplicate(urls, true));
        }
        cJSON_Delete(body);
        return signal;
    }
    const cJSON *type = Item(body, "type");
    const cJSON *login = Item(body, "login");
    const cJSON *sn = Item(login, "sn");
    if (!cJSON_IsString(type) || !*type->valuestring || !Integer(sn)) {
        cJSON_Delete(body);
        return nullptr;
    }
    const bool added = !strcmp(type->valuestring, "login-added");
    const bool updated = !strcmp(type->valuestring, "login-updated");
    const bool removed = !strcmp(type->valuestring, "login-removed");
    const bool login_event = added || updated || removed;
    cJSON *logins = cJSON_GetObjectItemCaseSensitive(hub->meta, "logins");
    int index = -1, i = 0;
    for (cJSON *p = logins->child; p; p = p->next, ++i)
        if (Item(p, "sn")->valuedouble == sn->valuedouble) {
            index = i;
            break;
        }
    const cJSON *known = index < 0 ? nullptr : cJSON_GetArrayItem(logins, index);
    const cJSON *status = Item(login, "status");
    const cJSON *platform = Item(login, "platform");
    const cJSON *user = Item(login, "user");
    if (login_event) {
        if (!Integer(status) || status->valuedouble > 4 || !cJSON_IsString(Item(login, "adapter")) ||
            (Item(login, "features") && !StringArray(Item(login, "features"))) ||
            (status->valuedouble == 1 && (!cJSON_IsString(platform) || !cJSON_IsString(Item(user, "id")))) ||
            (added ? index >= 0 : index < 0) || (added && cJSON_GetArraySize(logins) >= 16)) {
            cJSON_Delete(body);
            return nullptr;
        }
    } else {
        if (!known || Item(known, "status")->valuedouble != 1) {
            cJSON_Delete(body);
            return nullptr;
        }
        // Non-login events always carry the current identity, with precisely these three fields.
        cJSON *identity = cJSON_CreateObject();
        if (!identity || !cJSON_AddItemToObject(identity, "sn", cJSON_Duplicate(Item(known, "sn"), true)) ||
            !cJSON_AddItemToObject(identity, "platform", cJSON_Duplicate(Item(known, "platform"), true)) ||
            !cJSON_AddItemToObject(identity, "user", cJSON_Duplicate(Item(known, "user"), true))) {
            cJSON_Delete(identity);
            cJSON_Delete(body);
            return nullptr;
        }
        cJSON_ReplaceItemInObjectCaseSensitive(body, "login", identity);
    }
    if (hub->latest >= 9007199254740991ULL) {
        cJSON_Delete(body);
        return nullptr;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(body, "sn");
    if (!cJSON_AddNumberToObject(body, "sn", static_cast<double>(hub->latest + 1))) {
        cJSON_Delete(body);
        return nullptr;
    }
    if (!Item(body, "timestamp")) {
        timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        cJSON_AddNumberToObject(body, "timestamp", static_cast<double>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000);
    }
    if (!Integer(Item(body, "timestamp"))) {
        cJSON_Delete(body);
        return nullptr;
    }
    // Versioned contract metadata is additive to the Satori v1 event body. Legacy clients keep
    // reading `sn`/`timestamp`; contract-aware hosts use the explicit units and session epoch.
    const cJSON *ev_login = Item(body, "login");
    const cJSON *ev_user = ev_login ? Item(ev_login, "user") : nullptr;
    const char *ev_platform =
        ev_login && cJSON_IsString(Item(ev_login, "platform")) ? Item(ev_login, "platform")->valuestring : "";
    const char *ev_self = ev_user && cJSON_IsString(Item(ev_user, "id")) ? Item(ev_user, "id")->valuestring : "";
    char event_id[420];
    snprintf(event_id, sizeof(event_id), "%s:%s:%llu:%s", ev_platform, ev_self,
             static_cast<unsigned long long>(hub->latest + 1), type->valuestring);
    cJSON *contract_session = cJSON_CreateObject();
    if (!contract_session || !cJSON_AddStringToObject(body, "contract", "satori-link/v1") ||
        !cJSON_AddStringToObject(body, "kind", "event") || !cJSON_AddStringToObject(body, "layer", "standard") ||
        !cJSON_AddStringToObject(body, "event_id", event_id) ||
        !cJSON_AddNumberToObject(body, "sequence", static_cast<double>(hub->latest + 1)) ||
        !cJSON_AddNumberToObject(body, "timestamp_ms", Item(body, "timestamp")->valuedouble) ||
        !cJSON_AddNumberToObject(contract_session, "epoch", static_cast<double>(hub->session_epoch)) ||
        !cJSON_AddStringToObject(contract_session, "id", hub->session_id) ||
        !cJSON_AddItemToObject(body, "session", contract_session)) {
        cJSON_Delete(contract_session);
        cJSON_Delete(body);
        return nullptr;
    }
    signal = Envelope(0, body);
    if (!signal || strlen(signal) >= kEventSize) {
        free(signal);
        cJSON_Delete(body);
        return nullptr;
    }
    // The history keeps its own copy of the signal. Allocate it before anything is committed so
    // an allocation failure leaves the hub exactly as it was.
    char *stored = strdup(signal);
    if (!stored) {
        free(signal);
        cJSON_Delete(body);
        return nullptr;
    }
    if (login_event) {
        // Commit the new snapshot only after allocation and size validation succeed.
        cJSON *next_meta = cJSON_Duplicate(hub->meta, true);
        cJSON *copy = removed ? nullptr : cJSON_Duplicate(login, true);
        if (!next_meta || (!removed && !copy)) {
            cJSON_Delete(next_meta);
            cJSON_Delete(copy);
            free(stored);
            free(signal);
            cJSON_Delete(body);
            return nullptr;
        }
        if (copy && cJSON_IsObject(copy)) {
            cJSON_DeleteItemFromObjectCaseSensitive(copy, "session_epoch");
            cJSON_AddNumberToObject(copy, "session_epoch", static_cast<double>(hub->session_epoch));
        }
        cJSON *next_logins = cJSON_GetObjectItemCaseSensitive(next_meta, "logins");
        bool ok = true;
        if (removed)
            cJSON_DeleteItemFromArray(next_logins, index);
        else if (added)
            ok = cJSON_AddItemToArray(next_logins, copy);
        else
            ok = cJSON_ReplaceItemInArray(next_logins, index, copy);
        if (!ok) cJSON_Delete(copy);
        char *snapshot = cJSON_PrintUnformatted(next_meta);
        ok = ok && snapshot && strlen(snapshot) < 12000;
        free(snapshot);
        if (!ok) {
            cJSON_Delete(next_meta);
            free(stored);
            free(signal);
            cJSON_Delete(body);
            return nullptr;
        }
        cJSON_Delete(hub->meta);
        hub->meta = next_meta;
        int online = 0;
        const cJSON *first = nullptr;
        const cJSON *logins_now = Item(next_meta, "logins");
        for (const cJSON *p = logins_now ? logins_now->child : nullptr; p; p = p->next)
            if (Item(p, "status") && Item(p, "status")->valuedouble == 1 && !online++) first = p;
        const cJSON *who = first ? Item(first, "user") : nullptr;
        const cJSON *who_id = who ? Item(who, "id") : nullptr;
        const cJSON *who_nick = who ? Item(who, "nick") : nullptr;
        const cJSON *who_name = who ? Item(who, "name") : nullptr;
        pthread_mutex_lock(&g_login_mu);
        snprintf(g_primary_id, sizeof(g_primary_id), "%s", cJSON_IsString(who_id) ? who_id->valuestring : "");
        snprintf(g_primary_name, sizeof(g_primary_name), "%s",
                 cJSON_IsString(who_nick) && *who_nick->valuestring ? who_nick->valuestring
                 : cJSON_IsString(who_name)                         ? who_name->valuestring
                                                                    : "");
        pthread_mutex_unlock(&g_login_mu);
        g_login_count = online;
        NotifyStateChanged();
    }
    ++hub->latest;
    const size_t stored_size = strlen(stored);
    while (hub->count == kHistory || (hub->count && hub->bytes + stored_size > kHistoryBytes)) {
        auto &old = hub->history[hub->head];
        if (!old.login_event) hub->floor = old.sn;
        hub->lost_through = old.sn;
        hub->bytes -= old.json ? strlen(old.json) : 0;
        free(old.json);
        old.json = nullptr;
        hub->head = (hub->head + 1) % kHistory;
        --hub->count;
    }
    auto &entry = hub->history[(hub->head + hub->count++) % kHistory];
    entry.sn = hub->latest;
    entry.login_event = login_event;
    entry.json = stored;
    hub->bytes += stored_size;
    cJSON_Delete(body);
    return signal;
}
} // namespace satori
