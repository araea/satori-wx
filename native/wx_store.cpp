#include "wx_store.h"
#include "media.h"
#include "protocol.h"
#include "textbuf.h"
#include "wcdb.h"
#include "wx_message.h"
#include "xml_lite.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace satori {
namespace {
constexpr char kLibrary[] = "libWCDB.so";
constexpr int kPollLimit = 50;
constexpr int kBatch = 100;
constexpr int kListMax = 50;
} // namespace

// WeChat's own database is a second connection into a live SQLCipher file; every query costs a
// lock, a prepared statement and (for a group message) a chatroom blob copy. A page of 50 group
// messages used to ask for the same chatroom twice per row and the same sender contact several
// times. These small caches keep the read path off the database for the common repeated lookups;
// the TTL is deliberately short (seconds), so a rename or a new group member is visible without
// needing an invalidation callback, and a cache never changes what a write does.
struct ContactCacheEntry {
    char id[80];
    char alias[128];
    char remark[160];
    char nickname[128];
    char avatar[384];
    bool found;
    long long expires;
    ContactCacheEntry *next;
};
struct AvatarCacheEntry {
    char id[80];
    char url[384];
    long long expires;
    AvatarCacheEntry *next;
};
struct RoomCacheEntry {
    bool used;
    char name[80];
    char owner[80];
    char *memberlist;
    char *displayname;
    char *roomdata;
    int roomdata_size;
    long long expires;
};
constexpr int kContactBuckets = 1024;
constexpr int kAvatarBuckets = 256;
constexpr int kContactLimit = 4096;
constexpr int kAvatarLimit = 1024;
constexpr int kRoomCache = 64;
constexpr long long kContactTtlMs = 15 * 1000;
constexpr long long kAvatarTtlMs = 60 * 1000;
constexpr long long kRoomTtlMs = 3 * 1000;

struct Store {
    Wcdb *db;
    char self_id[80];
    char error[256];
    char account_dir[1100]; // <app>/MicroMsg/<hash>: where WeChat keeps this account's media
    char app_dir[1100];     // <app>: the app's private data directory
    long long skipped;      // rows the poller could not turn into an event (too large)
    // Authors of the last few hundred announced messages, so a later recall can name who wrote
    // the message (the recalled row itself no longer says).
    struct {
        long long id;
        char user[80];
    } authors[512];
    unsigned author_next;
    pthread_mutex_t mutex;
    // The module's own sends (see StoreSendBegin): open message.create windows per talker, and the
    // local ids of the last messages it created. Guarded by send_mutex, never held with `mutex`.
    struct {
        char talker[80];
        int busy;
        long long until_ms;
    } sending[8];
    long long sent_ids[64];
    unsigned sent_next;
    pthread_mutex_t send_mutex;
    // Read caches; never held while the store mutex is held.
    pthread_mutex_t cache_mutex;
    ContactCacheEntry *contacts[kContactBuckets];
    int contact_entries;
    AvatarCacheEntry *avatars[kAvatarBuckets];
    int avatar_entries;
    RoomCacheEntry rooms[kRoomCache];
};

namespace {
bool WatermarkRow(Wcdb *db, void *stmt, void *context) {
    *static_cast<long long *>(context) = WcdbIsNull(db, stmt, 0) ? -1 : WcdbInt(db, stmt, 0);
    return false;
}

long long WatermarkLocked(Store *store) {
    long long watermark = -1;
    if (!WcdbQuery(store->db, "SELECT max(rowid) FROM message", WatermarkRow, &watermark)) return -1;
    return watermark;
}

bool SafeSql(const char *text) {
    return text && *text && !strchr(text, '\'') && !strchr(text, '\\') && !strchr(text, '"');
}

// ---- read caches -----------------------------------------------------------------------------
long long CacheNow() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

unsigned HashText(const char *text) {
    unsigned hash = 2166136261u;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(text ? text : ""); *p; ++p)
        hash = (hash ^ *p) * 16777619u;
    return hash;
}

void CopyText(char *out, size_t capacity, const char *text) {
    if (!out || !capacity) return;
    if (!text) text = "";
    const size_t size = strlen(text);
    const size_t copied = size < capacity - 1 ? size : capacity - 1;
    memcpy(out, text, copied);
    out[copied] = 0;
}

struct Contact {
    char id[80] = {};
    char alias[128] = {};
    char remark[160] = {};
    char nickname[128] = {};
    char avatar[384] = {};
    bool found = false;
};

void CopyContact(const ContactCacheEntry &entry, Contact *out) {
    CopyText(out->id, sizeof(out->id), entry.id);
    CopyText(out->alias, sizeof(out->alias), entry.alias);
    CopyText(out->remark, sizeof(out->remark), entry.remark);
    CopyText(out->nickname, sizeof(out->nickname), entry.nickname);
    CopyText(out->avatar, sizeof(out->avatar), entry.avatar);
    out->found = entry.found;
}

void CacheContact(Store *store, const Contact &contact, long long ttl) {
    if (!store || !contact.id[0]) return;
    pthread_mutex_lock(&store->cache_mutex);
    const unsigned bucket = HashText(contact.id) % kContactBuckets;
    ContactCacheEntry *entry = nullptr;
    for (ContactCacheEntry *p = store->contacts[bucket]; p; p = p->next)
        if (!strcmp(p->id, contact.id)) {
            entry = p;
            break;
        }
    if (!entry) {
        if (store->contact_entries >= kContactLimit) {
            // A simple full clear keeps the hot set bounded without an LRU list that would need
            // its own lock and allocation bookkeeping. Contacts in a page are touched together.
            for (int i = 0; i < kContactBuckets; ++i) {
                ContactCacheEntry *p = store->contacts[i];
                while (p) {
                    ContactCacheEntry *next = p->next;
                    free(p);
                    p = next;
                }
                store->contacts[i] = nullptr;
            }
            store->contact_entries = 0;
        }
        entry = static_cast<ContactCacheEntry *>(calloc(1, sizeof(ContactCacheEntry)));
        if (!entry) {
            pthread_mutex_unlock(&store->cache_mutex);
            return;
        }
        entry->next = store->contacts[bucket];
        store->contacts[bucket] = entry;
        ++store->contact_entries;
    }
    CopyText(entry->id, sizeof(entry->id), contact.id);
    CopyText(entry->alias, sizeof(entry->alias), contact.alias);
    CopyText(entry->remark, sizeof(entry->remark), contact.remark);
    CopyText(entry->nickname, sizeof(entry->nickname), contact.nickname);
    CopyText(entry->avatar, sizeof(entry->avatar), contact.avatar);
    entry->found = contact.found;
    entry->expires = CacheNow() + ttl;
    pthread_mutex_unlock(&store->cache_mutex);
}

struct ContactQueryContext {
    Contact *out;
};

bool ContactQueryRow(Wcdb *db, void *stmt, void *context) {
    auto *query = static_cast<ContactQueryContext *>(context);
    Contact &contact = *query->out;
    CopyText(contact.id, sizeof(contact.id), WcdbText(db, stmt, 0));
    CopyText(contact.alias, sizeof(contact.alias), WcdbText(db, stmt, 1));
    CopyText(contact.remark, sizeof(contact.remark), WcdbText(db, stmt, 2));
    CopyText(contact.nickname, sizeof(contact.nickname), WcdbText(db, stmt, 3));
    const char *large = WcdbText(db, stmt, 4);
    const char *small = WcdbText(db, stmt, 5);
    if (large && (!strncmp(large, "http://", 7) || !strncmp(large, "https://", 8)))
        CopyText(contact.avatar, sizeof(contact.avatar), large);
    else if (small && (!strncmp(small, "http://", 7) || !strncmp(small, "https://", 8)))
        CopyText(contact.avatar, sizeof(contact.avatar), small);
    contact.found = true;
    return false;
}

// One contact, from the cache or one joined query. The join with img_flag is what keeps a page
// of group members from issuing a second query per avatar.
bool ContactLookup(Store *store, const char *id, Contact *out) {
    *out = Contact{};
    if (!store || !store->db || !id || !*id || strlen(id) >= sizeof(out->id) || !SafeSql(id)) return false;
    const long long now = CacheNow();
    pthread_mutex_lock(&store->cache_mutex);
    for (ContactCacheEntry *entry = store->contacts[HashText(id) % kContactBuckets]; entry; entry = entry->next) {
        if (strcmp(entry->id, id)) continue;
        if (entry->expires > now) {
            CopyContact(*entry, out);
            pthread_mutex_unlock(&store->cache_mutex);
            return out->found;
        }
        break;
    }
    pthread_mutex_unlock(&store->cache_mutex);

    char sql[420];
    snprintf(sql, sizeof(sql),
             "SELECT r.username, r.alias, r.conRemark, r.nickname, i.reserved2, i.reserved1 "
             "FROM rcontact r LEFT JOIN img_flag i ON i.username = r.username WHERE r.username = '%s' LIMIT 1",
             id);
    ContactQueryContext context{out};
    pthread_mutex_lock(&store->mutex);
    const bool joined = WcdbQuery(store->db, sql, ContactQueryRow, &context);
    if (!joined || !out->found) {
        // A database without the optional img_flag table (fixtures, old builds) must still
        // resolve contacts. Query the required table alone, with the avatar columns as NULL.
        *out = Contact{};
        snprintf(sql, sizeof(sql),
                 "SELECT username, alias, conRemark, nickname, NULL, NULL FROM rcontact WHERE username = '%s' LIMIT 1",
                 id);
        WcdbQuery(store->db, sql, ContactQueryRow, &context);
    }
    pthread_mutex_unlock(&store->mutex);
    CacheContact(store, *out, out->found ? kContactTtlMs : 5000);
    return out->found;
}

bool AvatarQueryLocked(Store *store, const char *username, char *out, size_t capacity) {
    // Caller holds store->mutex. The callback copies whichever cached URL is usable.
    struct Context {
        char *out;
        size_t capacity;
        bool found;
    } context{out, capacity, false};
    char sql[300];
    snprintf(sql, sizeof(sql), "SELECT reserved2, reserved1 FROM img_flag WHERE username = '%s' LIMIT 1", username);
    WcdbQuery(
        store->db, sql,
        [](Wcdb *db, void *stmt, void *raw) -> bool {
            auto *ctx = static_cast<Context *>(raw);
            for (int column = 0; column < 2; ++column) {
                const char *url = WcdbText(db, stmt, column);
                if (url && (!strncmp(url, "http://", 7) || !strncmp(url, "https://", 8)) &&
                    strlen(url) < ctx->capacity) {
                    snprintf(ctx->out, ctx->capacity, "%s", url);
                    ctx->found = true;
                    break;
                }
            }
            return false;
        },
        &context);
    return context.found;
}

void CacheAvatar(Store *store, const char *id, const char *url) {
    if (!store || !id || !*id || !url || !*url) return;
    const long long now = CacheNow();
    pthread_mutex_lock(&store->cache_mutex);
    const unsigned bucket = HashText(id) % kAvatarBuckets;
    AvatarCacheEntry *entry = nullptr;
    for (AvatarCacheEntry *p = store->avatars[bucket]; p; p = p->next)
        if (!strcmp(p->id, id)) {
            entry = p;
            break;
        }
    if (!entry) {
        if (store->avatar_entries >= kAvatarLimit) {
            for (int i = 0; i < kAvatarBuckets; ++i) {
                AvatarCacheEntry *p = store->avatars[i];
                while (p) {
                    AvatarCacheEntry *next = p->next;
                    free(p);
                    p = next;
                }
                store->avatars[i] = nullptr;
            }
            store->avatar_entries = 0;
        }
        entry = static_cast<AvatarCacheEntry *>(calloc(1, sizeof(AvatarCacheEntry)));
        if (!entry) {
            pthread_mutex_unlock(&store->cache_mutex);
            return;
        }
        entry->next = store->avatars[bucket];
        store->avatars[bucket] = entry;
        ++store->avatar_entries;
    }
    CopyText(entry->id, sizeof(entry->id), id);
    CopyText(entry->url, sizeof(entry->url), url);
    entry->expires = now + kAvatarTtlMs;
    pthread_mutex_unlock(&store->cache_mutex);
}

bool AvatarLookup(Store *store, const char *id, char *out, size_t capacity) {
    out[0] = 0;
    if (!store || !store->db || !id || !*id || strlen(id) >= 80 || !SafeSql(id)) return false;
    const long long now = CacheNow();
    pthread_mutex_lock(&store->cache_mutex);
    for (AvatarCacheEntry *entry = store->avatars[HashText(id) % kAvatarBuckets]; entry; entry = entry->next) {
        if (strcmp(entry->id, id)) continue;
        if (entry->expires > now) {
            CopyText(out, capacity, entry->url);
            pthread_mutex_unlock(&store->cache_mutex);
            return out[0] != 0;
        }
        break;
    }
    pthread_mutex_unlock(&store->cache_mutex);
    pthread_mutex_lock(&store->mutex);
    const bool found = AvatarQueryLocked(store, id, out, capacity);
    pthread_mutex_unlock(&store->mutex);
    if (found) CacheAvatar(store, id, out);
    return found;
}
} // namespace

Store *CreateStore(const char *path, const void *key, int key_size, int compatibility, const char *self_id) {
    return CreateStoreEx(kLibrary, path, key, key_size, compatibility, self_id);
}

Store *CreateStoreEx(const char *library, const char *path, const void *key, int key_size, int compatibility,
                     const char *self_id) {
    if (!library || !path) return nullptr;
    auto *store = static_cast<Store *>(calloc(1, sizeof(Store)));
    if (!store) return nullptr;
    if (pthread_mutex_init(&store->mutex, nullptr)) {
        free(store);
        return nullptr;
    }
    if (pthread_mutex_init(&store->send_mutex, nullptr)) {
        pthread_mutex_destroy(&store->mutex);
        free(store);
        return nullptr;
    }
    if (pthread_mutex_init(&store->cache_mutex, nullptr)) {
        pthread_mutex_destroy(&store->send_mutex);
        pthread_mutex_destroy(&store->mutex);
        free(store);
        return nullptr;
    }
    store->db = WcdbOpenEx(library, path, key, key_size, 0, compatibility, 0, 1);
    if (!store->db) {
        snprintf(store->error, sizeof(store->error), "open failed: %s", WcdbError(nullptr));
        pthread_mutex_destroy(&store->cache_mutex);
        pthread_mutex_destroy(&store->send_mutex);
        pthread_mutex_destroy(&store->mutex);
        free(store);
        return nullptr;
    }
    if (self_id) snprintf(store->self_id, sizeof(store->self_id), "%s", self_id);
    // <app>/MicroMsg/<hash>/EnMicroMsg.db -> its directory, and the app directory above MicroMsg.
    const char *slash = strrchr(path, '/');
    if (slash && static_cast<size_t>(slash - path) < sizeof(store->account_dir)) {
        snprintf(store->account_dir, sizeof(store->account_dir), "%.*s", static_cast<int>(slash - path), path);
        const char *marker = strstr(store->account_dir, "/MicroMsg/");
        if (marker)
            snprintf(store->app_dir, sizeof(store->app_dir), "%.*s", static_cast<int>(marker - store->account_dir),
                     store->account_dir);
    }
    WcdbExec(store->db, "PRAGMA query_only = 1");
    return store;
}

namespace {
void ClearCachesLocked(Store *store) {
    for (int i = 0; i < kContactBuckets; ++i) {
        ContactCacheEntry *entry = store->contacts[i];
        while (entry) {
            ContactCacheEntry *next = entry->next;
            free(entry);
            entry = next;
        }
        store->contacts[i] = nullptr;
    }
    store->contact_entries = 0;
    for (int i = 0; i < kAvatarBuckets; ++i) {
        AvatarCacheEntry *entry = store->avatars[i];
        while (entry) {
            AvatarCacheEntry *next = entry->next;
            free(entry);
            entry = next;
        }
        store->avatars[i] = nullptr;
    }
    store->avatar_entries = 0;
    for (auto &room : store->rooms) {
        free(room.memberlist);
        free(room.displayname);
        free(room.roomdata);
        room = RoomCacheEntry{};
    }
}
} // namespace

void StoreInvalidateCaches(Store *store) {
    if (!store) return;
    pthread_mutex_lock(&store->cache_mutex);
    ClearCachesLocked(store);
    pthread_mutex_unlock(&store->cache_mutex);
}

void DestroyStore(Store *store) {
    if (!store) return;
    if (store->db) WcdbClose(store->db);
    for (int i = 0; i < kContactBuckets; ++i) {
        ContactCacheEntry *entry = store->contacts[i];
        while (entry) {
            ContactCacheEntry *next = entry->next;
            free(entry);
            entry = next;
        }
    }
    for (int i = 0; i < kAvatarBuckets; ++i) {
        AvatarCacheEntry *entry = store->avatars[i];
        while (entry) {
            AvatarCacheEntry *next = entry->next;
            free(entry);
            entry = next;
        }
    }
    for (auto &room : store->rooms) {
        free(room.memberlist);
        free(room.displayname);
        free(room.roomdata);
    }
    pthread_mutex_destroy(&store->cache_mutex);
    pthread_mutex_destroy(&store->mutex);
    pthread_mutex_destroy(&store->send_mutex);
    free(store);
}

namespace {
long long MonotonicMs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}
// How long after a message.create ends its rows still count as the module's: the poller is woken
// by the database write within milliseconds, but WeChat can be frozen for seconds in between.
constexpr long long kSendGraceMs = 5000;

// Slot for `talker`: the one already open, else a free or expired one, else the oldest.
int SendSlot(Store *store, const char *talker, long long now) {
    int free_slot = -1, oldest = 0;
    for (int i = 0; i < 8; ++i) {
        auto &slot = store->sending[i];
        if (!strcmp(slot.talker, talker)) return i;
        if (free_slot < 0 && !slot.busy && slot.until_ms <= now) free_slot = i;
        if (slot.until_ms < store->sending[oldest].until_ms) oldest = i;
    }
    return free_slot >= 0 ? free_slot : oldest;
}

bool SentByModule(Store *store, const char *talker, long long id) {
    const long long now = MonotonicMs();
    bool mine = false;
    pthread_mutex_lock(&store->send_mutex);
    for (int i = 0; i < 64 && !mine; ++i) mine = store->sent_ids[i] == id;
    for (int i = 0; i < 8 && !mine; ++i) {
        const auto &slot = store->sending[i];
        mine = !strcmp(slot.talker, talker) && (slot.busy > 0 || now < slot.until_ms);
    }
    pthread_mutex_unlock(&store->send_mutex);
    return mine;
}
} // namespace

void StoreSendBegin(Store *store, const char *talker) {
    if (!store || !talker || strlen(talker) >= sizeof(store->sending[0].talker)) return;
    pthread_mutex_lock(&store->send_mutex);
    auto &slot = store->sending[SendSlot(store, talker, MonotonicMs())];
    if (strcmp(slot.talker, talker)) {
        snprintf(slot.talker, sizeof(slot.talker), "%s", talker);
        slot.busy = 0;
    }
    ++slot.busy;
    pthread_mutex_unlock(&store->send_mutex);
}

void StoreSendEnd(Store *store, const char *talker) {
    if (!store || !talker) return;
    pthread_mutex_lock(&store->send_mutex);
    for (int i = 0; i < 8; ++i) {
        auto &slot = store->sending[i];
        if (strcmp(slot.talker, talker)) continue;
        if (slot.busy > 0) --slot.busy;
        slot.until_ms = MonotonicMs() + kSendGraceMs;
        break;
    }
    pthread_mutex_unlock(&store->send_mutex);
}

void StoreNoteSent(Store *store, long long local_id) {
    if (!store || local_id <= 0) return;
    pthread_mutex_lock(&store->send_mutex);
    store->sent_ids[store->sent_next++ % 64] = local_id;
    pthread_mutex_unlock(&store->send_mutex);
}

bool StoreReady(Store *store) { return store && store->db; }
const char *StoreError(Store *store) { return store ? store->error : "no store"; }
const char *StoreAccountDir(Store *store) { return store ? store->account_dir : ""; }

const char *StoreSelfId(Store *store) { return store ? store->self_id : ""; }

long long StoreWatermark(Store *store) {
    if (!store || !store->db) return -1;
    pthread_mutex_lock(&store->mutex);
    const long long watermark = WatermarkLocked(store);
    pthread_mutex_unlock(&store->mutex);
    return watermark;
}

namespace {
// The public head-image URL WeChat cached for a contact (`img_flag`: reserved2 is the large
// picture, reserved1 the small one). Caller holds the store lock. False when there is none, or
// when the table does not exist: an avatar is never worth failing a lookup over.
bool AvatarLocked(Store *store, const char *username, char *out, size_t capacity) {
    out[0] = 0;
    if (!store || !store->db || !username || strlen(username) >= 80 || !SafeSql(username)) return false;
    const long long now = CacheNow();
    pthread_mutex_lock(&store->cache_mutex);
    for (AvatarCacheEntry *entry = store->avatars[HashText(username) % kAvatarBuckets]; entry; entry = entry->next) {
        if (strcmp(entry->id, username)) continue;
        if (entry->expires > now) {
            CopyText(out, capacity, entry->url);
            pthread_mutex_unlock(&store->cache_mutex);
            return out[0] != 0;
        }
        break;
    }
    pthread_mutex_unlock(&store->cache_mutex);
    const bool found = AvatarQueryLocked(store, username, out, capacity);
    if (found) CacheAvatar(store, username, out);
    return found;
}

cJSON *UserObject(const char *username, const char *alias, const char *remark, const char *nickname,
                  const char *avatar = nullptr) {
    cJSON *user = cJSON_CreateObject();
    if (!user) return nullptr;
    cJSON_AddStringToObject(user, "id", username ? username : "");
    const char *name = (remark && *remark) ? remark : alias;
    if (name && *name) cJSON_AddStringToObject(user, "name", name);
    if (nickname && *nickname) cJSON_AddStringToObject(user, "nick", nickname);
    if (avatar && *avatar) cJSON_AddStringToObject(user, "avatar", avatar);
    return user;
}

const char *ContactName(const char *alias, const char *remark, const char *nickname) {
    if (remark && *remark) return remark;
    if (nickname && *nickname) return nickname;
    return alias ? alias : "";
}

// kind: 1 = friend List<Friend>, 0 = guild, 2 = channel.
struct ContactContext {
    Store *store;
    cJSON *data;
    long long rowids[64];
    int rows;
    int limit;
    int kind;
};

bool ContactRow(Wcdb *db, void *stmt, void *context) {
    auto *list = static_cast<ContactContext *>(context);
    const char *username = WcdbText(db, stmt, 0);
    const char *alias = WcdbText(db, stmt, 1);
    const char *remark = WcdbText(db, stmt, 2);
    const char *nickname = WcdbText(db, stmt, 3);
    if (list->rows < list->limit + 1) list->rowids[list->rows] = WcdbInt(db, stmt, 4);
    if (list->kind == 1) {
        cJSON *entry = cJSON_CreateObject();
        char avatar[512];
        AvatarLocked(list->store, username, avatar, sizeof(avatar));
        cJSON *user = UserObject(username, alias, remark, nickname, avatar);
        if (entry && user) {
            cJSON_AddItemToObject(entry, "user", user);
            if (nickname && *nickname) cJSON_AddStringToObject(entry, "nick", nickname);
            cJSON_AddItemToArray(list->data, entry);
        } else {
            cJSON_Delete(entry);
            cJSON_Delete(user);
        }
    } else {
        cJSON *object = cJSON_CreateObject();
        if (object) {
            cJSON_AddStringToObject(object, "id", username ? username : "");
            const char *name = ContactName(alias, remark, nickname);
            if (name && *name) cJSON_AddStringToObject(object, "name", name);
            if (list->kind == 2)
                cJSON_AddNumberToObject(object, "type", username && strstr(username, "@chatroom") ? 0 : 1);
            cJSON_AddItemToArray(list->data, object);
        }
    }
    ++list->rows;
    return list->rows <= list->limit;
}

cJSON *ContactList(Store *store, const char *sql, int kind, int limit) {
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    if (limit < 1) limit = 50;
    if (limit > 60) limit = 60;
    ContactContext list{store, data, {}, 0, limit, kind};
    const bool ok = WcdbQuery(store->db, sql, ContactRow, &list);
    if (ok && list.rows > limit) {
        const int index = cJSON_GetArraySize(data);
        if (index > 0) cJSON_DeleteItemFromArray(data, index - 1);
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%lld", list.rowids[limit - 1]);
        cJSON_AddStringToObject(result, "next", buffer);
    }
    return result;
}

cJSON *OneContact(Store *store, const char *id, int kind) {
    Contact contact;
    if (!ContactLookup(store, id, &contact) || !contact.found) return nullptr;
    if (kind == 1) return UserObject(contact.id, contact.alias, contact.remark, contact.nickname, contact.avatar);
    cJSON *object = cJSON_CreateObject();
    if (!object) return nullptr;
    cJSON_AddStringToObject(object, "id", contact.id);
    const char *name = ContactName(contact.alias, contact.remark, contact.nickname);
    if (name && *name) cJSON_AddStringToObject(object, "name", name);
    if (kind == 2) cJSON_AddNumberToObject(object, "type", strstr(contact.id, "@chatroom") ? 0 : 1);
    return object;
}

bool Cursor(const char *next, long long *cursor) {
    *cursor = 0;
    if (!next || !*next) return true;
    char *end = nullptr;
    *cursor = strtoll(next, &end, 10);
    return end && !*end && *cursor > 0;
}
} // namespace

cJSON *StoreUserGet(Store *store, const char *user_id) { return OneContact(store, user_id, 1); }
bool StoreAvatar(Store *store, const char *user_id, char *out, size_t capacity) {
    if (!out || capacity == 0) return false;
    out[0] = 0;
    return AvatarLookup(store, user_id, out, capacity);
}
cJSON *StoreGuildGet(Store *store, const char *guild_id) { return OneContact(store, guild_id, 0); }

cJSON *StoreChannelGet(Store *store, const char *channel_id) {
    cJSON *channel = OneContact(store, channel_id, 2);
    if (channel) return channel;
    // Unknown id: still describe it as a direct channel rather than failing.
    if (!store || !store->db || !SafeSql(channel_id)) return nullptr;
    cJSON *object = cJSON_CreateObject();
    if (!object) return nullptr;
    cJSON_AddStringToObject(object, "id", channel_id);
    cJSON_AddNumberToObject(object, "type", strstr(channel_id, "@chatroom") ? 0 : 1);
    return object;
}

cJSON *StoreFriendList(Store *store, const char *next, int limit) {
    if (!store || !store->db) return nullptr;
    long long cursor = 0;
    if (!Cursor(next, &cursor)) return nullptr;
    pthread_mutex_lock(&store->mutex);
    char sql[640];
    if (cursor > 0)
        snprintf(
            sql, sizeof(sql),
            "SELECT username, alias, conRemark, nickname, rowid FROM rcontact "
            "WHERE (type & 3) = 3 AND deleteFlag = 0 AND username NOT LIKE '%%@chatroom' AND username NOT LIKE 'gh_%%' "
            "AND username != '%s' AND rowid > %lld ORDER BY rowid LIMIT %d",
            store->self_id, cursor, limit + 1);
    else
        snprintf(
            sql, sizeof(sql),
            "SELECT username, alias, conRemark, nickname, rowid FROM rcontact "
            "WHERE (type & 3) = 3 AND deleteFlag = 0 AND username NOT LIKE '%%@chatroom' AND username NOT LIKE 'gh_%%' "
            "AND username != '%s' ORDER BY rowid LIMIT %d",
            store->self_id, limit + 1);
    cJSON *result = ContactList(store, sql, 1, limit);
    pthread_mutex_unlock(&store->mutex);
    return result;
}

cJSON *StoreGuildList(Store *store, const char *next, int limit) {
    if (!store || !store->db) return nullptr;
    long long cursor = 0;
    if (!Cursor(next, &cursor)) return nullptr;
    pthread_mutex_lock(&store->mutex);
    char sql[640];
    if (cursor > 0)
        snprintf(sql, sizeof(sql),
                 "SELECT username, alias, conRemark, nickname, rowid FROM rcontact "
                 "WHERE username LIKE '%%@chatroom' AND deleteFlag = 0 AND rowid > %lld ORDER BY rowid LIMIT %d",
                 cursor, limit + 1);
    else
        snprintf(sql, sizeof(sql),
                 "SELECT username, alias, conRemark, nickname, rowid FROM rcontact "
                 "WHERE username LIKE '%%@chatroom' AND deleteFlag = 0 ORDER BY rowid LIMIT %d",
                 limit + 1);
    cJSON *result = ContactList(store, sql, 0, limit);
    pthread_mutex_unlock(&store->mutex);
    return result;
}

cJSON *StoreChannelList(Store *store, const char *guild_id, const char *next, int limit) {
    (void)next;
    (void)limit;
    cJSON *channel = StoreChannelGet(store, guild_id);
    if (!channel) return nullptr;
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        cJSON_Delete(channel);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    cJSON_AddItemToArray(data, channel);
    return result;
}

namespace {
constexpr int kMemberMax = 512;                   // WeChat group member ceiling
constexpr char kNameSeparator[] = "\xE3\x80\x81"; // U+3001, WeChat's member display-name joiner

// A chatroom row, copied out of the statement so the lock can be released before use.
struct Chatroom {
    char *memberlist;
    char *displayname;
    char *roomdata;
    int roomdata_size;
    char roomowner[80];
};

void FreeChatroom(Chatroom *room) {
    free(room->memberlist);
    free(room->displayname);
    free(room->roomdata);
    room->memberlist = nullptr;
    room->displayname = nullptr;
    room->roomdata = nullptr;
    room->roomdata_size = 0;
}

// Caller owns the copies inside *room and must call FreeChatroom. Locks internally.
bool LoadChatroom(Store *store, const char *guild_id, Chatroom *room) {
    room->memberlist = nullptr;
    room->displayname = nullptr;
    room->roomdata = nullptr;
    room->roomdata_size = 0;
    room->roomowner[0] = 0;
    if (!store || !store->db || !SafeSql(guild_id)) return false;
    pthread_mutex_lock(&store->mutex);
    char sql[400];
    snprintf(sql, sizeof(sql),
             "SELECT memberlist, displayname, roomowner, roomdata FROM chatroom WHERE chatroomname = '%s' LIMIT 1",
             guild_id);
    struct Context {
        Chatroom *room;
        int found;
    };
    Context context{room, 0};
    WcdbRow row = [](Wcdb *db, void *stmt, void *raw) -> bool {
        auto *ctx = static_cast<Context *>(raw);
        const char *members = WcdbText(db, stmt, 0);
        const char *names = WcdbText(db, stmt, 1);
        const char *owner = WcdbText(db, stmt, 2);
        int blob_size = 0;
        const void *blob = WcdbBlob(db, stmt, 3, &blob_size);
        if (members && *members) {
            const size_t size = strlen(members);
            ctx->room->memberlist = static_cast<char *>(malloc(size + 1));
            if (ctx->room->memberlist) memcpy(ctx->room->memberlist, members, size + 1);
        }
        if (names && *names) {
            const size_t size = strlen(names);
            ctx->room->displayname = static_cast<char *>(malloc(size + 1));
            if (ctx->room->displayname) memcpy(ctx->room->displayname, names, size + 1);
        }
        // The member flags live in this protobuf blob; keep a private copy because the
        // statement is stepped again before the caller gets to read it.
        if (blob && blob_size > 0) {
            ctx->room->roomdata = static_cast<char *>(malloc(size_t(blob_size)));
            if (ctx->room->roomdata) {
                memcpy(ctx->room->roomdata, blob, size_t(blob_size));
                ctx->room->roomdata_size = blob_size;
            }
        }
        if (owner) snprintf(ctx->room->roomowner, sizeof(ctx->room->roomowner), "%s", owner);
        ctx->found = 1;
        return false;
    };
    WcdbQuery(store->db, sql, row, &context);
    pthread_mutex_unlock(&store->mutex);
    if (!context.found) {
        FreeChatroom(room);
        return false;
    }
    return true;
}

// Copies a cache entry into caller-owned buffers, exactly like LoadChatroom's own result.
void CopyRoom(const RoomCacheEntry &entry, Chatroom *room) {
    room->memberlist = entry.memberlist ? strdup(entry.memberlist) : nullptr;
    room->displayname = entry.displayname ? strdup(entry.displayname) : nullptr;
    room->roomdata_size = entry.roomdata_size;
    room->roomdata = nullptr;
    if (entry.roomdata && entry.roomdata_size > 0) {
        room->roomdata = static_cast<char *>(malloc(static_cast<size_t>(entry.roomdata_size)));
        if (room->roomdata)
            memcpy(room->roomdata, entry.roomdata, static_cast<size_t>(entry.roomdata_size));
        else
            room->roomdata_size = 0;
    }
    snprintf(room->roomowner, sizeof(room->roomowner), "%s", entry.owner);
}

void CacheRoom(Store *store, const char *name, const Chatroom &room) {
    const long long now = CacheNow();
    pthread_mutex_lock(&store->cache_mutex);
    RoomCacheEntry *slot = nullptr;
    for (auto &entry : store->rooms) {
        if (entry.used && !strcmp(entry.name, name)) {
            slot = &entry;
            break;
        }
        if (!entry.used && !slot) slot = &entry;
    }
    if (!slot) {
        // All 64 slots are live (a user in more than 64 groups): replace the oldest.
        slot = &store->rooms[0];
        for (auto &entry : store->rooms)
            if (entry.expires < slot->expires) slot = &entry;
    }
    free(slot->memberlist);
    free(slot->displayname);
    free(slot->roomdata);
    slot->memberlist = room.memberlist ? strdup(room.memberlist) : nullptr;
    slot->displayname = room.displayname ? strdup(room.displayname) : nullptr;
    slot->roomdata = nullptr;
    slot->roomdata_size = room.roomdata_size;
    if (room.roomdata && room.roomdata_size > 0) {
        slot->roomdata = static_cast<char *>(malloc(static_cast<size_t>(room.roomdata_size)));
        if (slot->roomdata)
            memcpy(slot->roomdata, room.roomdata, static_cast<size_t>(room.roomdata_size));
        else
            slot->roomdata_size = 0;
    }
    slot->used = true;
    CopyText(slot->name, sizeof(slot->name), name);
    CopyText(slot->owner, sizeof(slot->owner), room.roomowner);
    slot->expires = now + kRoomTtlMs;
    pthread_mutex_unlock(&store->cache_mutex);
}

// The roster of a group, typically requested twice per group message (once for the membership,
// once for the guild object). The database row is copied once and reused for a few seconds; the
// copies handed to callers stay private, so SplitMembers can still mutate them in place.
bool LoadChatroomCached(Store *store, const char *guild_id, Chatroom *room) {
    if (!store || !guild_id || !*guild_id) return false;
    const long long now = CacheNow();
    pthread_mutex_lock(&store->cache_mutex);
    for (const auto &entry : store->rooms) {
        if (!entry.used || strcmp(entry.name, guild_id)) continue;
        if (entry.expires > now) {
            CopyRoom(entry, room);
            pthread_mutex_unlock(&store->cache_mutex);
            return true;
        }
        break;
    }
    pthread_mutex_unlock(&store->cache_mutex);
    if (!LoadChatroom(store, guild_id, room)) return false;
    CacheRoom(store, guild_id, *room);
    return true;
}

// Splits in place and returns borrowed pointers into the mutated buffer.
int SplitMembers(char *list, const char **out, int max) {
    int count = 0;
    char *cursor = list;
    while (cursor && *cursor && count < max) {
        char *end = strchr(cursor, ';');
        if (end) *end = 0;
        out[count++] = cursor;
        cursor = end ? end + 1 : nullptr;
    }
    return count;
}

int SplitNames(char *names, const char **out, int max) {
    int count = 0;
    if (!names) return 0;
    char *cursor = names;
    while (*cursor && count < max) {
        char *end = strstr(cursor, kNameSeparator);
        if (end) *end = 0;
        out[count++] = cursor;
        if (!end) break;
        cursor = end + sizeof(kNameSeparator) - 1;
    }
    return count;
}

// ---- roomdata: the per-member flag bitfield -------------------------------------------
// WeChat caches each chatroom member's flags in the `chatroom.roomdata` protobuf:
//   ChatRoomData  { repeated ChatRoomMember member = 1; ... }
//   ChatRoomMember{ string userName = 1; ... int32 flag = 3; ... }
// Bit 2048 of `flag` is the group-admin bit the app itself tests. The blob is small and
// fully local, so a tiny hand-rolled reader keeps this out of the (unreadable) app code.

bool ProtoVarint(const unsigned char *bytes, size_t size, size_t *cursor, uint64_t *out) {
    uint64_t value = 0;
    int shift = 0;
    while (*cursor < size) {
        const unsigned char byte = bytes[(*cursor)++];
        value |= static_cast<uint64_t>(byte & 0x7f) << shift;
        if (!(byte & 0x80)) {
            *out = value;
            return true;
        }
        shift += 7;
        if (shift > 63) return false;
    }
    return false;
}

// Advances past a field of the given wire type. False on malformed or truncated input.
bool ProtoSkip(const unsigned char *bytes, size_t size, size_t *cursor, unsigned wire) {
    uint64_t length = 0;
    switch (wire) {
        case 0: return ProtoVarint(bytes, size, cursor, &length);
        case 1: *cursor += 8; break;
        case 2:
            if (!ProtoVarint(bytes, size, cursor, &length) || *cursor > size || length > size - *cursor) return false;
            *cursor += static_cast<size_t>(length);
            break;
        case 5: *cursor += 4; break;
        default: return false;
    }
    return *cursor <= size;
}

// One ChatRoomMember: true when it is `user_id`; `admin` then reflects bit 2048.
bool ProtoMember(const unsigned char *bytes, size_t size, const char *user_id, bool *admin) {
    const char *name = nullptr;
    size_t name_size = 0, cursor = 0;
    uint64_t flags = 0;
    bool has_flags = false;
    while (cursor < size) {
        uint64_t key = 0;
        if (!ProtoVarint(bytes, size, &cursor, &key)) return false;
        const unsigned field = static_cast<unsigned>(key >> 3), wire = static_cast<unsigned>(key & 7);
        if (field == 1 && wire == 2) {
            uint64_t length = 0;
            if (!ProtoVarint(bytes, size, &cursor, &length) || length > size - cursor) return false;
            name = reinterpret_cast<const char *>(bytes + cursor);
            name_size = static_cast<size_t>(length);
            cursor += name_size;
        } else if (field == 3 && wire == 0) {
            if (!ProtoVarint(bytes, size, &cursor, &flags)) return false;
            has_flags = true;
        } else if (!ProtoSkip(bytes, size, &cursor, wire)) {
            return false;
        }
    }
    if (!name || name_size != strlen(user_id) || memcmp(name, user_id, name_size)) return false;
    *admin = has_flags && (flags & 2048) != 0;
    return true;
}

// Whether `user_id` carries the admin bit in this roomdata blob. A member without an entry
// (or without flags) is simply not an admin.
bool RoomAdmin(const char *data, int size, const char *user_id) {
    if (!data || size <= 0 || !user_id || !*user_id) return false;
    const auto *bytes = reinterpret_cast<const unsigned char *>(data);
    const size_t total = static_cast<size_t>(size);
    size_t cursor = 0;
    while (cursor < total) {
        uint64_t key = 0;
        if (!ProtoVarint(bytes, total, &cursor, &key)) return false;
        const unsigned field = static_cast<unsigned>(key >> 3), wire = static_cast<unsigned>(key & 7);
        if (field == 1 && wire == 2) {
            uint64_t length = 0;
            if (!ProtoVarint(bytes, total, &cursor, &length) || length > total - cursor) return false;
            bool admin = false;
            if (ProtoMember(bytes + cursor, static_cast<size_t>(length), user_id, &admin)) return admin;
            cursor += static_cast<size_t>(length);
        } else if (!ProtoSkip(bytes, total, &cursor, wire)) {
            return false;
        }
    }
    return false;
}

// A Satori User for a member id; falls back to {"id": ...} when rcontact has no row.
cJSON *MemberUser(Store *store, const char *id) {
    cJSON *user = OneContact(store, id, 1);
    if (user) return user;
    user = cJSON_CreateObject();
    if (user) cJSON_AddStringToObject(user, "id", id ? id : "");
    return user;
}

cJSON *MemberObject(Store *store, const char *id, const char *group_name) {
    cJSON *member = cJSON_CreateObject();
    if (!member) return nullptr;
    cJSON *user = MemberUser(store, id);
    if (user) cJSON_AddItemToObject(member, "user", user);
    // The in-group alias is what the group actually shows; keep the contact name on `user`.
    if (group_name && *group_name) cJSON_AddStringToObject(member, "nick", group_name);
    return member;
}

cJSON *RoleObject(const char *id, const char *name) {
    cJSON *role = cJSON_CreateObject();
    if (role) {
        cJSON_AddStringToObject(role, "id", id);
        cJSON_AddStringToObject(role, "name", name);
    }
    return role;
}

cJSON *RoleList(const char *id, const char *name) {
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    if (id) cJSON_AddItemToArray(data, RoleObject(id, name));
    return result;
}
} // namespace

cJSON *StoreGuildMemberList(Store *store, const char *guild_id, const char *next, int limit) {
    if (!store || !store->db) return nullptr;
    if (limit < 1) limit = 50;
    if (limit > kListMax) limit = kListMax;
    long long offset = 0;
    if (next && *next) {
        char *end = nullptr;
        offset = strtoll(next, &end, 10);
        if (!end || *end || offset < 0) return nullptr;
    }
    Chatroom room{};
    if (!LoadChatroomCached(store, guild_id, &room)) return nullptr;
    const char *ids[kMemberMax];
    const char *names[kMemberMax];
    const int total = SplitMembers(room.memberlist, ids, kMemberMax);
    const int named = SplitNames(room.displayname, names, kMemberMax);
    // The display-name list is positional; only trust it when it lines up with memberlist.
    const bool aligned = named == total;
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        FreeChatroom(&room);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    int index = static_cast<int>(offset);
    int added = 0;
    for (; index < total && added < limit; ++index) {
        cJSON *member = MemberObject(store, ids[index], aligned ? names[index] : nullptr);
        if (!member) continue;
        cJSON_AddItemToArray(data, member);
        ++added;
    }
    if (index < total) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d", index);
        cJSON_AddStringToObject(result, "next", buffer);
    }
    FreeChatroom(&room);
    return result;
}

cJSON *StoreGuildMemberGet(Store *store, const char *guild_id, const char *user_id) {
    if (!store || !store->db || !SafeSql(user_id)) return nullptr;
    Chatroom room{};
    if (!LoadChatroomCached(store, guild_id, &room)) return nullptr;
    const char *ids[kMemberMax];
    const char *names[kMemberMax];
    const int total = SplitMembers(room.memberlist, ids, kMemberMax);
    const int named = SplitNames(room.displayname, names, kMemberMax);
    const bool aligned = named == total;
    cJSON *member = nullptr;
    for (int i = 0; i < total; ++i) {
        if (!strcmp(ids[i], user_id)) {
            member = MemberObject(store, user_id, aligned ? names[i] : nullptr);
            break;
        }
    }
    FreeChatroom(&room);
    return member;
}

cJSON *StoreGuildRoleList(Store *store, const char *guild_id) {
    Chatroom room{};
    if (!LoadChatroomCached(store, guild_id, &room)) return nullptr;
    FreeChatroom(&room);
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    cJSON_AddItemToArray(data, RoleObject("owner", "群主"));
    cJSON_AddItemToArray(data, RoleObject("admin", "管理员"));
    cJSON_AddItemToArray(data, RoleObject("member", "成员"));
    return result;
}

cJSON *StoreMemberRoleList(Store *store, const char *guild_id, const char *user_id) {
    if (!store || !store->db || !SafeSql(user_id)) return nullptr;
    Chatroom room{};
    if (!LoadChatroomCached(store, guild_id, &room)) return nullptr;
    const bool owner = !strcmp(room.roomowner, user_id);
    // Read the admin bit before splitting mutates the member list.
    const bool admin = !owner && RoomAdmin(room.roomdata, room.roomdata_size, user_id);
    const char *ids[kMemberMax];
    const int total = SplitMembers(room.memberlist, ids, kMemberMax);
    bool present = false;
    for (int i = 0; i < total; ++i) {
        if (!strcmp(ids[i], user_id)) {
            present = true;
            break;
        }
    }
    FreeChatroom(&room);
    if (!present) return RoleList(nullptr, nullptr);
    if (owner) return RoleList("owner", "群主");
    return admin ? RoleList("admin", "管理员") : RoleList("member", "成员");
}

cJSON *StoreAtAllQuota(Store *store, const char *guild_id) {
    if (!store || !store->db || !strstr(guild_id, "@chatroom")) return nullptr;
    const char *self = StoreSelfId(store);
    Chatroom room{};
    if (!*self || !LoadChatroomCached(store, guild_id, &room)) return nullptr;
    const bool owner = !strcmp(room.roomowner, self);
    const bool allowed = owner || RoomAdmin(room.roomdata, room.roomdata_size, self);
    FreeChatroom(&room);
    cJSON *result = cJSON_CreateObject();
    if (!result) return nullptr;
    cJSON_AddBoolToObject(result, "allowed", allowed);
    // WeChat counts nothing per day; null keeps the shape satori-qq answers with.
    cJSON_AddNullToObject(result, "remaining");
    cJSON_AddNullToObject(result, "group_remaining");
    cJSON_AddStringToObject(result, "reason", allowed ? "" : "只有群主和管理员能 @所有人");
    return result;
}
} // namespace satori

// ==== messages ===============================================================================
// Rows are copied out of the statement (under the store lock) and only then decoded, because
// building a Satori message needs more lookups (contact, group member, quoted message) and the
// lock is not recursive. Nothing below may be called with the lock held.
namespace satori {
namespace {
constexpr char kRowColumns[] = "rowid, msgId, msgSvrId, type, isSend, createTime, talker, content, imgPath, lvbuffer";

struct Row {
    long long rowid, id, svr_id, create_time;
    int type, is_send;
    char *talker, *content, *img_path, *msg_source;
};

void FreeRow(Row &row) {
    free(row.talker);
    free(row.content);
    free(row.img_path);
    free(row.msg_source);
    row = Row{};
}

char *Dup(const char *text) { return strdup(text ? text : ""); }

// The <msgsource> XML WeChat keeps in `lvbuffer`, behind a few bytes of binary header.
char *ExtractMsgSource(const void *blob, int size) {
    if (!blob || size <= 0) return nullptr;
    const char *begin = static_cast<const char *>(memmem(blob, static_cast<size_t>(size), "<msgsource>", 11));
    if (!begin) return nullptr;
    const char *end_of_blob = static_cast<const char *>(blob) + size;
    const char *stop =
        static_cast<const char *>(memmem(begin, static_cast<size_t>(end_of_blob - begin), "</msgsource>", 12));
    if (!stop) return nullptr;
    stop += 12;
    char *copy = static_cast<char *>(malloc(static_cast<size_t>(stop - begin) + 1));
    if (!copy) return nullptr;
    memcpy(copy, begin, static_cast<size_t>(stop - begin));
    copy[stop - begin] = 0;
    return copy;
}

struct RowSink {
    Row *rows;
    int count, max;
};

bool CopyRow(Wcdb *db, void *stmt, void *context) {
    auto *sink = static_cast<RowSink *>(context);
    if (sink->count >= sink->max) return false;
    Row &row = sink->rows[sink->count];
    row = Row{};
    row.rowid = WcdbInt(db, stmt, 0);
    row.id = WcdbInt(db, stmt, 1);
    row.svr_id = WcdbInt(db, stmt, 2);
    row.type = static_cast<int>(WcdbInt(db, stmt, 3));
    row.is_send = static_cast<int>(WcdbInt(db, stmt, 4));
    row.create_time = WcdbInt(db, stmt, 5);
    row.talker = Dup(WcdbText(db, stmt, 6));
    row.content = Dup(WcdbText(db, stmt, 7));
    row.img_path = Dup(WcdbText(db, stmt, 8));
    int size = 0;
    const void *blob = WcdbBlob(db, stmt, 9, &size);
    row.msg_source = ExtractMsgSource(blob, size);
    ++sink->count;
    return true;
}

// Copies up to `max` rows of `sql` (which must select kRowColumns). False on a query error, in
// which case the caller must not treat the (possibly empty) result as "nothing there".
bool FetchRows(Store *store, const char *sql, Row *rows, int max, int *count) {
    RowSink sink{rows, 0, max};
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(store->db, sql, CopyRow, &sink);
    pthread_mutex_unlock(&store->mutex);
    *count = sink.count;
    return ok;
}

MessageRow View(const Row &row) {
    MessageRow view;
    view.id = row.id;
    view.svr_id = row.svr_id;
    view.type = row.type;
    view.is_send = row.is_send;
    view.create_time = row.create_time;
    view.talker = row.talker ? row.talker : "";
    view.content = row.content ? row.content : "";
    view.img_path = row.img_path ? row.img_path : "";
    view.msg_source = row.msg_source ? row.msg_source : "";
    return view;
}

// The local id of the message a reply quotes. WeChat records the pair in `MsgQuote`, but the
// row may land a moment after the message itself, so fall back to the quoted server id from
// the reply's own XML.
struct QuoteIds {
    long long local, server;
};
bool QuoteRow(Wcdb *db, void *stmt, void *context) {
    auto *ids = static_cast<QuoteIds *>(context);
    ids->local = WcdbInt(db, stmt, 0);
    ids->server = WcdbInt(db, stmt, 1);
    return false;
}
bool LocalIdRow(Wcdb *db, void *stmt, void *context) {
    *static_cast<long long *>(context) = WcdbInt(db, stmt, 0);
    return false;
}
bool FindQuotedId(Store *store, long long reply_id, const char *server_id, char *out, size_t capacity) {
    out[0] = 0;
    long long local = 0;
    char sql[200];
    pthread_mutex_lock(&store->mutex);
    // The reply's own XML names the quoted server id, and message.msgSvrId is indexed.
    long long server = server_id && *server_id ? atoll(server_id) : 0;
    if (server > 0) {
        snprintf(sql, sizeof(sql), "SELECT msgId FROM message WHERE msgSvrId = %lld LIMIT 1", server);
        WcdbQuery(store->db, sql, LocalIdRow, &local);
    }
    if (local <= 0) {
        // WeChat's own pairing table (unindexed on msgId, but small); the row may land a moment
        // after the message itself, which is why it is the fallback rather than the first choice.
        QuoteIds ids{0, 0};
        snprintf(sql, sizeof(sql), "SELECT quotedMsgId, quotedMsgSvrId FROM MsgQuote WHERE msgId = %lld LIMIT 1",
                 reply_id);
        WcdbQuery(store->db, sql, QuoteRow, &ids);
        local = ids.local;
        if (local <= 0 && ids.server > 0) {
            snprintf(sql, sizeof(sql), "SELECT msgId FROM message WHERE msgSvrId = %lld LIMIT 1", ids.server);
            WcdbQuery(store->db, sql, LocalIdRow, &local);
        }
    }
    pthread_mutex_unlock(&store->mutex);
    if (local <= 0) return false;
    snprintf(out, capacity, "%lld", local);
    return true;
}

struct Parts {
    cJSON *channel = nullptr, *guild = nullptr, *user = nullptr, *member = nullptr;
};
void FreeParts(Parts &parts) {
    cJSON_Delete(parts.channel);
    cJSON_Delete(parts.guild);
    cJSON_Delete(parts.user);
    cJSON_Delete(parts.member);
    parts = Parts{};
}

// Who wrote the row, and where. Group senders come with their in-group nickname.
void BuildParts(Store *store, const Row &row, const Decoded &decoded, Parts *parts) {
    const char *talker = row.talker ? row.talker : "";
    const bool group = strstr(talker, "@chatroom") != nullptr;
    char sender[96];
    if (row.is_send && store->self_id[0])
        snprintf(sender, sizeof(sender), "%s", store->self_id);
    else if (decoded.sender[0])
        snprintf(sender, sizeof(sender), "%s", decoded.sender);
    else
        snprintf(sender, sizeof(sender), "%s", talker);
    if (group) {
        cJSON *member = StoreGuildMemberGet(store, talker, sender);
        if (member) {
            parts->user = cJSON_DetachItemFromObjectCaseSensitive(member, "user");
            parts->member = member;
        }
        parts->guild = OneContact(store, talker, 0);
        if (!parts->guild) {
            parts->guild = cJSON_CreateObject();
            if (parts->guild) cJSON_AddStringToObject(parts->guild, "id", talker);
        }
    }
    if (!parts->user) parts->user = MemberUser(store, sender);
    parts->channel = cJSON_CreateObject();
    if (parts->channel) {
        cJSON_AddStringToObject(parts->channel, "id", talker);
        cJSON_AddNumberToObject(parts->channel, "type", group ? 0 : 1);
        const cJSON *name = parts->guild ? cJSON_GetObjectItemCaseSensitive(parts->guild, "name") : nullptr;
        if (cJSON_IsString(name) && *name->valuestring)
            cJSON_AddStringToObject(parts->channel, "name", name->valuestring);
    }
}

// A reply's `<quote>` element and `message.quote`. With the quoted message's local id the
// element is a bare reference (what Satori clients resolve); without one it carries the
// quoted text itself so the reply still reads.
char *ComposeContent(Store *store, const Row &row, const Decoded &decoded, cJSON **quote) {
    *quote = nullptr;
    if (decoded.kind != MsgKind::Quote) return strdup(decoded.content ? decoded.content : "");
    char quoted_id[24];
    const bool known = FindQuotedId(store, row.id, decoded.refer_svr_id, quoted_id, sizeof(quoted_id));
    TextBuf escaped;
    escaped.Text(decoded.refer_text ? decoded.refer_text : "");
    TextBuf out;
    if (known) {
        out.Append("<quote id=\"");
        out.Attr(quoted_id);
        out.Append("\"/>");
    } else {
        out.Append("<quote>");
        if (decoded.refer_user[0]) {
            out.Append("<author user-id=\"");
            out.Attr(decoded.refer_user);
            out.Append("\"");
            if (decoded.refer_name[0]) {
                out.Append(" nickname=\"");
                out.Attr(decoded.refer_name);
                out.Append("\"");
            }
            out.Append("/>");
        }
        if (escaped.data) out.Append(escaped.data, escaped.size);
        out.Append("</quote>");
    }
    out.Append(decoded.content ? decoded.content : "");
    cJSON *object = cJSON_CreateObject();
    if (object) {
        if (known) cJSON_AddStringToObject(object, "id", quoted_id);
        cJSON_AddStringToObject(object, "content", escaped.data ? escaped.data : "");
        if (decoded.refer_user[0]) {
            cJSON *user = cJSON_CreateObject();
            if (user) {
                cJSON_AddStringToObject(user, "id", decoded.refer_user);
                if (decoded.refer_name[0]) cJSON_AddStringToObject(user, "name", decoded.refer_name);
                cJSON_AddItemToObject(object, "user", user);
            }
        }
        *quote = object;
    }
    return out.Take();
}

// The Satori Message for a decoded, deliverable row. `keep`, when given, receives the channel /
// guild / user / member the event wrapper needs (ownership moves to the caller); otherwise they
// are discarded.
cJSON *BuildMessage(Store *store, const Row &row, const Decoded &decoded, Parts *keep) {
    Parts parts;
    BuildParts(store, row, decoded, &parts);
    cJSON *quote = nullptr;
    char *content = ComposeContent(store, row, decoded, &quote);
    cJSON *message = cJSON_CreateObject();
    if (!message || !content || !parts.channel || !parts.user) {
        cJSON_Delete(message);
        cJSON_Delete(quote);
        free(content);
        FreeParts(parts);
        return nullptr;
    }
    char id[24];
    snprintf(id, sizeof(id), "%lld", row.id);
    cJSON_AddStringToObject(message, "id", id);
    cJSON_AddStringToObject(message, "content", content);
    cJSON_AddNumberToObject(message, "created_at", static_cast<double>(row.create_time));
    free(content);
    cJSON_AddItemToObject(message, "channel", cJSON_Duplicate(parts.channel, true));
    cJSON_AddItemToObject(message, "user", cJSON_Duplicate(parts.user, true));
    if (parts.guild) cJSON_AddItemToObject(message, "guild", cJSON_Duplicate(parts.guild, true));
    if (parts.member) cJSON_AddItemToObject(message, "member", cJSON_Duplicate(parts.member, true));
    if (quote) cJSON_AddItemToObject(message, "quote", quote);
    if (keep)
        *keep = parts;
    else
        FreeParts(parts);
    return message;
}

// The event wrapper Satori wants around a message: the resources are promoted to the top and
// leave the `message` itself.
char *MessageEventJson(int login_sn, const char *type, cJSON *message, Parts &parts, double timestamp,
                       bool manual_self = false) {
    cJSON *root = cJSON_CreateObject();
    cJSON *login = cJSON_CreateObject();
    if (!root || !login) {
        cJSON_Delete(root);
        cJSON_Delete(login);
        return nullptr;
    }
    cJSON_AddNumberToObject(login, "sn", login_sn);
    cJSON_AddItemToObject(root, "login", login);
    cJSON_AddStringToObject(root, "type", type);
    cJSON_AddNumberToObject(root, "timestamp", timestamp);
    if (parts.channel) {
        cJSON_AddItemToObject(root, "channel", parts.channel);
        parts.channel = nullptr;
    }
    if (parts.guild) {
        cJSON_AddItemToObject(root, "guild", parts.guild);
        parts.guild = nullptr;
    }
    if (parts.user) {
        cJSON_AddItemToObject(root, "user", parts.user);
        parts.user = nullptr;
    }
    if (parts.member) {
        cJSON_AddItemToObject(root, "member", parts.member);
        parts.member = nullptr;
    }
    // Resource promotion (the protocol overview): what the event carries at the top level is not
    // repeated inside `message`. `message.get` / `message.list` keep the nested form.
    static const char *const kPromoted[] = {"channel", "guild", "user", "member"};
    for (const char *key : kPromoted) cJSON_DeleteItemFromObjectCaseSensitive(message, key);
    cJSON_AddItemToObject(root, "message", message);
    if (manual_self) {
        // Same shape as satori-qq's extension: the account's own message, typed by its owner.
        cJSON *extension = cJSON_CreateObject();
        if (extension) {
            cJSON_AddBoolToObject(extension, "manual_self", 1);
            cJSON_AddItemToObject(root, "satori_wx", extension);
        }
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return text;
}

bool AllDigits(const char *text) {
    if (!text || !*text) return false;
    for (const char *p = text; *p; ++p)
        if (*p < '0' || *p > '9') return false;
    return strlen(text) < 19;
}

// Rows of a channel that can be chat messages at all; the decoder makes the final call.
constexpr char kNotSystem[] = "(type & 65535) NOT IN (10000, 10002)";

// A position in a channel's history. Pages are ordered by (createTime, msgId), which is what
// the (talker, createTime) index serves without a sort; a token is just the msgId, and its time
// is looked up. (Ordering by rowid alone would make SQLite collect and sort every row of a busy
// chat for each page.)
struct HistoryPos {
    long long time = 0, id = 0;
};

struct Page {
    cJSON *messages[kListMax + 1];
    long long ids[kListMax + 1];
    long long times[kListMax + 1];
    int count = 0;
};

void FreePage(Page &page) {
    for (int i = 0; i < page.count; ++i) cJSON_Delete(page.messages[i]);
    page.count = 0;
}

bool TimeRow(Wcdb *db, void *stmt, void *context) {
    *static_cast<long long *>(context) = WcdbInt(db, stmt, 0);
    return false;
}
// The position of message `id`; false when the row is gone (a stale token).
bool CursorOf(Store *store, long long id, HistoryPos *out) {
    char sql[120];
    snprintf(sql, sizeof(sql), "SELECT createTime FROM message WHERE msgId = %lld", id);
    long long time = -1;
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(store->db, sql, TimeRow, &time);
    pthread_mutex_unlock(&store->mutex);
    if (!ok || time < 0) return false;
    out->time = time;
    out->id = id;
    return true;
}

// Walks away from `bound` and gathers up to `want` deliverable messages (system rows and
// bookkeeping do not count, so a page is never short just because a tip sat in the way). The
// bound itself is excluded.
bool CollectPage(Store *store, const char *channel, bool ascending, bool bounded, HistoryPos bound, int want,
                 Page *page) {
    Row rows[kBatch];
    while (page->count < want) {
        char sql[800];
        char condition[64] = "";
        if (bounded)
            snprintf(condition, sizeof(condition), " AND createTime %s %lld", ascending ? ">=" : "<=", bound.time);
        snprintf(sql, sizeof(sql),
                 "SELECT %s FROM message WHERE talker = '%s' AND %s%s ORDER BY createTime %s, msgId %s LIMIT %d",
                 kRowColumns, channel, kNotSystem, condition, ascending ? "ASC" : "DESC", ascending ? "ASC" : "DESC",
                 kBatch);
        int count = 0;
        const bool ok = FetchRows(store, sql, rows, kBatch, &count);
        HistoryPos last = bound;
        for (int i = 0; i < count; ++i) {
            const Row &row = rows[i];
            last.time = row.create_time;
            last.id = row.id;
            // Rows that share the bound's timestamp are on the far side of it by id.
            const bool tied =
                bounded && row.create_time == bound.time && (ascending ? row.id <= bound.id : row.id >= bound.id);
            if (!tied && page->count < want) {
                Decoded decoded;
                DecodeMessage(View(row), store->self_id, &decoded);
                if (decoded.deliver) {
                    cJSON *message = BuildMessage(store, row, decoded, nullptr);
                    if (message) {
                        page->messages[page->count] = message;
                        page->ids[page->count] = row.id;
                        page->times[page->count] = row.create_time;
                        ++page->count;
                    }
                }
            }
        }
        for (int i = 0; i < count; ++i) FreeRow(rows[i]);
        if (!ok) return false;
        if (count < kBatch) break;
        bounded = true;
        bound = last;
    }
    return true;
}

bool ExistsRow(Wcdb *, void *, void *context) {
    *static_cast<bool *>(context) = true;
    return false;
}
// Whether the channel has a chat row beyond `at` (before it, or after it) in the same order.
bool HasBeyond(Store *store, const char *channel, HistoryPos at, bool after) {
    char sql[500];
    snprintf(
        sql, sizeof(sql),
        "SELECT 1 FROM message WHERE talker = '%s' AND %s AND createTime %s %lld AND (createTime %s %lld OR msgId %s %lld) LIMIT 1",
        channel, kNotSystem, after ? ">=" : "<=", at.time, after ? ">" : "<", at.time, after ? ">" : "<", at.id);
    bool found = false;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, ExistsRow, &found);
    pthread_mutex_unlock(&store->mutex);
    return found;
}

void ReversePage(Page &page) {
    for (int i = 0, j = page.count - 1; i < j; ++i, --j) {
        cJSON *message = page.messages[i];
        page.messages[i] = page.messages[j];
        page.messages[j] = message;
        const long long id = page.ids[i];
        page.ids[i] = page.ids[j];
        page.ids[j] = id;
        const long long time = page.times[i];
        page.times[i] = page.times[j];
        page.times[j] = time;
    }
}
} // namespace

long long StoreSkipped(Store *store) { return store ? __atomic_load_n(&store->skipped, __ATOMIC_RELAXED) : 0; }

long long StorePoll(Store *store, long long since, int login_sn, bool (*emit)(void *context, const char *event),
                    void *context, bool *more) {
    if (more) *more = false;
    if (!store || !store->db || !emit) return since;
    char sql[300];
    snprintf(sql, sizeof(sql), "SELECT %s FROM message WHERE rowid > %lld ORDER BY rowid ASC LIMIT %d", kRowColumns,
             since, kPollLimit);
    Row rows[kPollLimit];
    int count = 0;
    // A failed read must not move the watermark: WeChat may be mid-write, and the same rows are
    // simply read again on the next pass.
    if (!FetchRows(store, sql, rows, kPollLimit, &count)) {
        for (int i = 0; i < count; ++i) FreeRow(rows[i]);
        return since;
    }
    long long last = since;
    bool stalled = false;
    for (int i = 0; i < count; ++i) {
        if (!stalled) {
            Decoded decoded;
            DecodeMessage(View(rows[i]), store->self_id, &decoded);
            if (decoded.deliver) {
                Parts parts;
                cJSON *message = BuildMessage(store, rows[i], decoded, &parts);
                const char *author = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(parts.user, "id"));
                char author_copy[80] = {};
                if (author) snprintf(author_copy, sizeof(author_copy), "%s", author);
                const bool manual_self =
                    rows[i].is_send && !SentByModule(store, rows[i].talker ? rows[i].talker : "", rows[i].id);
                char *text = message ? MessageEventJson(login_sn, "message-created", message, parts,
                                                        static_cast<double>(rows[i].create_time), manual_self)
                                     : nullptr;
                FreeParts(parts);
                if (text && strlen(text) >= kEventSize) {
                    free(text);
                    text = nullptr;
                    __atomic_fetch_add(&store->skipped, 1LL, __ATOMIC_RELAXED);
                }
                if (text) {
                    const bool accepted = emit(context, text);
                    free(text);
                    if (accepted && author_copy[0]) {
                        auto &slot = store->authors[store->author_next++ % 512];
                        slot.id = rows[i].id;
                        snprintf(slot.user, sizeof(slot.user), "%s", author_copy);
                    }
                    // The bus is full: keep this row for the next pass rather than lose it.
                    if (!accepted) stalled = true;
                }
            }
            if (!stalled) last = rows[i].rowid;
        }
        FreeRow(rows[i]);
    }
    if (more) *more = !stalled && count == kPollLimit;
    return last;
}

cJSON *StoreMessageGet(Store *store, const char *channel_id, const char *message_id) {
    if (!store || !store->db || !SafeSql(channel_id) || !AllDigits(message_id)) return nullptr;
    const long long wanted = atoll(message_id);
    // The local id first (primary key), then WeChat's server id (indexed with the talker): two
    // cheap lookups rather than one OR that would scan the channel.
    char sql[600];
    Row rows[1];
    int count = 0;
    snprintf(sql, sizeof(sql), "SELECT %s FROM message WHERE msgId = %lld AND talker = '%s'", kRowColumns, wanted,
             channel_id);
    if (!FetchRows(store, sql, rows, 1, &count)) return nullptr;
    if (count < 1) {
        snprintf(sql, sizeof(sql), "SELECT %s FROM message WHERE talker = '%s' AND msgSvrId = %lld LIMIT 1",
                 kRowColumns, channel_id, wanted);
        if (!FetchRows(store, sql, rows, 1, &count) || count < 1) return nullptr;
    }
    Decoded decoded;
    DecodeMessage(View(rows[0]), store->self_id, &decoded);
    cJSON *message = decoded.deliver ? BuildMessage(store, rows[0], decoded, nullptr) : nullptr;
    FreeRow(rows[0]);
    return message;
}

cJSON *StoreMessageList(Store *store, const char *channel_id, const char *next, const char *direction, int limit,
                        const char *order) {
    if (!store || !store->db || !SafeSql(channel_id)) return nullptr;
    if (limit < 1) limit = kListMax;
    if (limit > kListMax) limit = kListMax;
    const bool has_cursor = next && *next;
    if (has_cursor && !AllDigits(next)) return nullptr;
    HistoryPos cursor;
    if (has_cursor && !CursorOf(store, atoll(next), &cursor)) return nullptr; // a token for a row that no longer exists
    // Without a cursor the only sensible direction is "before the newest".
    const bool after = has_cursor && direction && !strcmp(direction, "after");
    const bool around = has_cursor && direction && !strcmp(direction, "around");
    const bool descending = order && !strcmp(order, "desc");

    Page older, newer;
    bool ok = true;
    if (around) {
        // The anchor itself is the first (newest) row of the "older" walk from just past it.
        HistoryPos past{cursor.time, cursor.id + 1};
        const int before = limit / 2 + 1 > limit ? limit : limit / 2 + 1;
        ok = CollectPage(store, channel_id, false, true, past, before, &older);
        ok = ok && CollectPage(store, channel_id, true, true, cursor, limit - older.count, &newer);
    } else if (after) {
        ok = CollectPage(store, channel_id, true, true, cursor, limit, &newer);
    } else {
        ok = CollectPage(store, channel_id, false, has_cursor, cursor, limit, &older);
    }
    if (!ok) {
        FreePage(older);
        FreePage(newer);
        return nullptr;
    }
    ReversePage(older); // older pages are gathered newest-first; the result is oldest-first

    // At most `limit` in total by construction, so everything fits.
    Page all;
    for (int i = 0; i < older.count; ++i) {
        all.messages[all.count] = older.messages[i];
        all.ids[all.count] = older.ids[i];
        all.times[all.count++] = older.times[i];
    }
    for (int i = 0; i < newer.count; ++i) {
        all.messages[all.count] = newer.messages[i];
        all.ids[all.count] = newer.ids[i];
        all.times[all.count++] = newer.times[i];
    }
    older.count = newer.count = 0;

    HistoryPos oldest, newest;
    if (all.count) {
        oldest = HistoryPos{all.times[0], all.ids[0]};
        newest = HistoryPos{all.times[all.count - 1], all.ids[all.count - 1]};
    }
    if (descending) ReversePage(all);
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        FreePage(all);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    for (int i = 0; i < all.count; ++i) cJSON_AddItemToArray(data, all.messages[i]);
    if (all.count) {
        char token[32];
        if (HasBeyond(store, channel_id, oldest, false)) {
            snprintf(token, sizeof(token), "%lld", oldest.id);
            cJSON_AddStringToObject(result, "prev", token);
        }
        if (HasBeyond(store, channel_id, newest, true)) {
            snprintf(token, sizeof(token), "%lld", newest.id);
            cJSON_AddStringToObject(result, "next", token);
        }
    }
    return result;
}

// ---- search and context ---------------------------------------------------------------------
namespace {
// Escapes a user string for a single-quoted SQL literal used with LIKE ... ESCAPE '\'.
bool SqlLike(const char *input, char *out, size_t capacity) {
    size_t used = 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(input); *p; ++p) {
        const char *replacement = nullptr;
        if (*p == '\'')
            replacement = "''";
        else if (*p == '\\')
            replacement = "\\\\";
        else if (*p == '%')
            replacement = "\\%";
        else if (*p == '_')
            replacement = "\\_";
        const size_t need = replacement ? strlen(replacement) : 1;
        if (used + need + 1 >= capacity) return false;
        if (replacement)
            memcpy(out + used, replacement, need);
        else
            out[used] = static_cast<char>(*p);
        used += need;
    }
    out[used] = 0;
    return true;
}

bool SearchCursor(const char *next, long long *time, long long *id) {
    *time = 0;
    *id = 0;
    if (!next || !*next) return true;
    char *end = nullptr;
    const long long parsed_time = strtoll(next, &end, 10);
    if (!end || *end != ':' || parsed_time < 0) return false;
    char *end2 = nullptr;
    const long long parsed_id = strtoll(end + 1, &end2, 10);
    if (!end2 || *end2 || parsed_id <= 0) return false;
    *time = parsed_time;
    *id = parsed_id;
    return true;
}
} // namespace

cJSON *StoreMessageSearch(Store *store, const char *query, const char *channel_id, const char *user_id,
                          long long before, long long after, const char *next, int limit) {
    if (!store || !store->db || !query || !*query || strlen(query) > 240) return nullptr;
    if (channel_id && *channel_id && !SafeSql(channel_id)) return nullptr;
    if (limit < 1) limit = 20;
    if (limit > 50) limit = 50;
    long long cursor_time = 0, cursor_id = 0;
    if (!SearchCursor(next, &cursor_time, &cursor_id)) return nullptr;
    char pattern[640];
    if (!SqlLike(query, pattern, sizeof(pattern))) return nullptr;
    char where[1600];
    int written = snprintf(where, sizeof(where), "content LIKE '%%%s%%' ESCAPE '\\'", pattern);
    if (written < 0 || static_cast<size_t>(written) >= sizeof(where)) return nullptr;
    if (channel_id && *channel_id) {
        written +=
            snprintf(where + written, sizeof(where) - static_cast<size_t>(written), " AND talker = '%s'", channel_id);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(where)) return nullptr;
    }
    if (before > 0) {
        written +=
            snprintf(where + written, sizeof(where) - static_cast<size_t>(written), " AND createTime < %lld", before);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(where)) return nullptr;
    }
    if (after > 0) {
        written +=
            snprintf(where + written, sizeof(where) - static_cast<size_t>(written), " AND createTime > %lld", after);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(where)) return nullptr;
    }
    if (cursor_id > 0) {
        written += snprintf(where + written, sizeof(where) - static_cast<size_t>(written),
                            " AND (createTime < %lld OR (createTime = %lld AND msgId < %lld))", cursor_time,
                            cursor_time, cursor_id);
        if (written < 0 || static_cast<size_t>(written) >= sizeof(where)) return nullptr;
    }
    constexpr int kSearchBatch = 200;
    char sql[2300];
    snprintf(sql, sizeof(sql), "SELECT %s FROM message WHERE %s ORDER BY createTime DESC, msgId DESC LIMIT %d",
             kRowColumns, where, kSearchBatch);
    Row rows[kSearchBatch];
    int count = 0;
    if (!FetchRows(store, sql, rows, kSearchBatch, &count)) {
        for (int i = 0; i < count; ++i) FreeRow(rows[i]);
        return nullptr;
    }
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        for (int i = 0; i < count; ++i) FreeRow(rows[i]);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    int found = 0, scanned = 0;
    long long last_time = 0, last_id = 0;
    for (int i = 0; i < count && found < limit; ++i) {
        Row &row = rows[i];
        last_time = row.create_time;
        last_id = row.id;
        ++scanned;
        Decoded decoded;
        DecodeMessage(View(row), store->self_id, &decoded);
        if (!decoded.deliver) {
            FreeRow(row);
            continue;
        }
        if (user_id && *user_id) {
            const char *sender = row.is_send && store->self_id[0] ? store->self_id
                                 : decoded.sender[0]              ? decoded.sender
                                                                  : (row.talker ? row.talker : "");
            if (strcmp(sender, user_id)) {
                FreeRow(row);
                continue;
            }
        }
        cJSON *message = BuildMessage(store, row, decoded, nullptr);
        FreeRow(row);
        if (!message) continue;
        cJSON_AddItemToArray(data, message);
        ++found;
    }
    // Free any rows the limit stopped us from examining. They are not part of the page.
    for (int i = scanned; i < count; ++i) FreeRow(rows[i]);
    if ((found == limit || scanned == count) && count == kSearchBatch) {
        char token[48];
        snprintf(token, sizeof(token), "%lld:%lld", last_time, last_id);
        cJSON_AddStringToObject(result, "next", token);
    } else if (found == limit && count < kSearchBatch) {
        char token[48];
        snprintf(token, sizeof(token), "%lld:%lld", last_time, last_id);
        cJSON_AddStringToObject(result, "next", token);
    }
    return result;
}

cJSON *StoreMessageContext(Store *store, const char *channel_id, const char *message_id, int before, int after) {
    if (!store || !store->db || !SafeSql(channel_id) || !AllDigits(message_id)) return nullptr;
    if (before < 0) before = 0;
    if (after < 0) after = 0;
    if (before > 40) before = 40;
    if (after > 40) after = 40;
    HistoryPos anchor;
    if (!CursorOf(store, atoll(message_id), &anchor)) return nullptr;
    cJSON *target = StoreMessageGet(store, channel_id, message_id);
    if (!target) return nullptr;
    Page older, newer;
    bool ok = CollectPage(store, channel_id, false, true, anchor, before, &older);
    ok = ok && CollectPage(store, channel_id, true, true, anchor, after, &newer);
    if (!ok) {
        FreePage(older);
        FreePage(newer);
        cJSON_Delete(target);
        return nullptr;
    }
    ReversePage(older);
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        FreePage(older);
        FreePage(newer);
        cJSON_Delete(target);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    for (int i = 0; i < older.count; ++i) cJSON_AddItemToArray(data, older.messages[i]);
    cJSON_AddItemToArray(data, target);
    for (int i = 0; i < newer.count; ++i) cJSON_AddItemToArray(data, newer.messages[i]);
    cJSON_AddNumberToObject(result, "anchor", older.count);
    HistoryPos oldest = older.count ? HistoryPos{older.times[0], older.ids[0]} : anchor;
    HistoryPos newest = newer.count ? HistoryPos{newer.times[newer.count - 1], newer.ids[newer.count - 1]} : anchor;
    char token[32];
    if (HasBeyond(store, channel_id, oldest, false)) {
        snprintf(token, sizeof(token), "%lld", older.count ? older.ids[0] : anchor.id);
        cJSON_AddStringToObject(result, "prev", token);
    }
    if (HasBeyond(store, channel_id, newest, true)) {
        snprintf(token, sizeof(token), "%lld", newer.count ? newer.ids[newer.count - 1] : anchor.id);
        cJSON_AddStringToObject(result, "next", token);
    }
    // The page arrays borrowed their cJSON pointers into `data`; clearing the counts makes
    // FreePage a no-op. FreePage is still used by the error path above.
    older.count = newer.count = 0;
    FreePage(older);
    FreePage(newer);
    return result;
}

// ---- media files ------------------------------------------------------------------------------
namespace {
bool SafeName(const char *name) {
    const size_t n = name ? strlen(name) : 0;
    if (!n || n > 120 || strstr(name, "..")) return false;
    for (size_t i = 0; i < n; ++i) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              c == '.'))
            return false;
    }
    return true;
}

bool HexToken(const char *text, size_t length) {
    if (strlen(text) != length) return false;
    for (size_t i = 0; i < length; ++i)
        if (!((text[i] >= '0' && text[i] <= '9') || (text[i] >= 'a' && text[i] <= 'f'))) return false;
    return true;
}

// Reads the first bytes of a regular file and names what it is. "" means a WeChat-private
// image container (wxgf) no client can open; null means unreadable or not a regular file.
const char *SniffImage(const char *path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return nullptr;
    struct stat info{};
    unsigned char head[16] = {};
    const bool regular = !fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size > 0;
    const ssize_t got = regular ? read(fd, head, sizeof(head)) : -1;
    close(fd);
    if (got < 4) return nullptr;
    if (head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) return "image/jpeg";
    if (head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G') return "image/png";
    if (!memcmp(head, "GIF8", 4)) return "image/gif";
    if (got >= 12 && !memcmp(head, "RIFF", 4) && !memcmp(head + 8, "WEBP", 4)) return "image/webp";
    return "";
}

bool RegularFile(const char *path) {
    struct stat info{};
    return !stat(path, &info) && S_ISREG(info.st_mode) && info.st_size > 0;
}

// The extension decides the type of received files; anything unknown downloads as bytes.
const char *TypeByExtension(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    static const struct {
        const char *ext, *type;
    } table[] = {
        {".pdf", "application/pdf"},
        {".zip", "application/zip"},
        {".txt", "text/plain; charset=utf-8"},
        {".json", "application/json"},
        {".mp4", "video/mp4"},
        {".mp3", "audio/mpeg"},
        {".png", "image/png"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".gif", "image/gif"},
        {".webp", "image/webp"},
        {".doc", "application/msword"},
        {".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {".xls", "application/vnd.ms-excel"},
        {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {".ppt", "application/vnd.ms-powerpoint"},
        {".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
    };
    for (const auto &entry : table)
        if (!strcasecmp(dot, entry.ext)) return entry.type;
    return "application/octet-stream";
}

struct MediaRow {
    bool found;
    char img_path[256];
    char xml_md5[40];
    char full_path[1400];
};
bool MediaRowCallback(Wcdb *db, void *stmt, void *context) {
    auto *media = static_cast<MediaRow *>(context);
    media->found = true;
    const char *img_path = WcdbText(db, stmt, 0);
    snprintf(media->img_path, sizeof(media->img_path), "%s", img_path ? img_path : "");
    const char *content = WcdbText(db, stmt, 1);
    // The XML follows the optional "sender:" header; both emoji and image name their md5 there.
    const char *xml = content ? strstr(content, "<msg") : nullptr;
    if (xml) {
        char md5[40] = {};
        XmlSlice root = XmlDocument(xml);
        if (!XmlGetAttribute(root, "msg/emoji", "md5", md5, sizeof(md5)))
            XmlGetAttribute(root, "msg/img", "md5", md5, sizeof(md5));
        snprintf(media->xml_md5, sizeof(media->xml_md5), "%s", md5);
    }
    return false;
}
bool FilePathRow(Wcdb *db, void *stmt, void *context) {
    auto *media = static_cast<MediaRow *>(context);
    const char *path = WcdbText(db, stmt, 0);
    if (path) snprintf(media->full_path, sizeof(media->full_path), "%s", path);
    return false;
}

// "THUMBNAIL_DIRPATH://th_<md5>", "th_<md5>hd", "<md5>": the 32 hex digits inside.
bool ImageHash(const char *img_path, char *out) {
    for (const char *p = img_path; *p; ++p) {
        size_t n = 0;
        while (p[n] && ((p[n] >= '0' && p[n] <= '9') || (p[n] >= 'a' && p[n] <= 'f'))) ++n;
        if (n >= 32) {
            memcpy(out, p, 32);
            out[32] = 0;
            return true;
        }
        p += n;
        if (!*p) break;
    }
    return false;
}
} // namespace

bool StoreMediaFile(Store *store, const char *kind, long long msg_id, char *path, size_t path_capacity,
                    char *content_type, size_t type_capacity) {
    if (!store || !store->db || !kind || msg_id <= 0 || !store->account_dir[0]) return false;
    char sql[200];
    MediaRow media{};
    pthread_mutex_lock(&store->mutex);
    snprintf(sql, sizeof(sql), "SELECT imgPath, content FROM message WHERE msgId = %lld LIMIT 1", msg_id);
    WcdbQuery(store->db, sql, MediaRowCallback, &media);
    if (media.found && !strcmp(kind, "file")) {
        snprintf(sql, sizeof(sql), "SELECT fileFullPath FROM appattach WHERE msgInfoId = %lld LIMIT 1", msg_id);
        WcdbQuery(store->db, sql, FilePathRow, &media);
    }
    pthread_mutex_unlock(&store->mutex);
    if (!media.found) return false;

    char candidate[1500];
    auto accept = [&](const char *file, const char *type) {
        if (strlen(file) >= path_capacity || strlen(type) >= type_capacity) return false;
        memcpy(path, file, strlen(file) + 1);
        memcpy(content_type, type, strlen(type) + 1);
        return true;
    };

    if (!strcmp(kind, "image") || !strcmp(kind, "emoji")) {
        char hashes[2][40] = {};
        int hash_count = 0;
        if (!strcmp(kind, "image") && ImageHash(media.img_path, hashes[hash_count])) ++hash_count;
        if (HexToken(media.xml_md5, 32)) {
            snprintf(hashes[hash_count], sizeof(hashes[0]), "%s", media.xml_md5);
            ++hash_count;
        }
        for (int h = 0; h < hash_count; ++h) {
            const char *hash = hashes[h];
            const char *names[5];
            char dirs[8], pattern[5][80];
            int names_count = 0;
            if (!strcmp(kind, "emoji")) {
                snprintf(pattern[0], sizeof(pattern[0]), "emoji/%s", hash);
                names[names_count++] = pattern[0];
            } else {
                snprintf(dirs, sizeof(dirs), "%.2s/%.2s", hash, hash + 2);
                snprintf(pattern[0], sizeof(pattern[0]), "image2/%s/%s", dirs, hash);
                snprintf(pattern[1], sizeof(pattern[1]), "image2/%s/%s.jpg", dirs, hash);
                snprintf(pattern[2], sizeof(pattern[2]), "image2/%s/th_%shd", dirs, hash);
                snprintf(pattern[3], sizeof(pattern[3]), "image2/%s/th_%s", dirs, hash);
                for (int i = 0; i < 4; ++i) names[names_count++] = pattern[i];
            }
            for (int i = 0; i < names_count; ++i) {
                snprintf(candidate, sizeof(candidate), "%s/%s", store->account_dir, names[i]);
                const char *type = SniffImage(candidate);
                if (type && *type) return accept(candidate, type); // "" = wxgf: keep looking for a smaller, usable copy
            }
        }
        return false;
    }
    if (!strcmp(kind, "voice")) {
        if (!SafeName(media.img_path)) return false;
        char md5[33];
        Md5Hex(media.img_path, strlen(media.img_path), md5);
        snprintf(candidate, sizeof(candidate), "%s/voice2/%.2s/%.2s/msg_%s.amr", store->account_dir, md5, md5 + 2,
                 media.img_path);
        return RegularFile(candidate) && accept(candidate, "audio/silk");
    }
    if (!strcmp(kind, "video") || !strcmp(kind, "videothumb")) {
        if (!SafeName(media.img_path)) return false;
        const bool thumb = !strcmp(kind, "videothumb");
        snprintf(candidate, sizeof(candidate), "%s/video/%s.%s", store->account_dir, media.img_path,
                 thumb ? "jpg" : "mp4");
        return RegularFile(candidate) && accept(candidate, thumb ? "image/jpeg" : "video/mp4");
    }
    if (!strcmp(kind, "file")) {
        const char *file = media.full_path;
        if (*file != '/' || strstr(file, "..")) return false;
        // Only files WeChat itself keeps: its private data, or its folder on shared storage.
        char private_prefix[1110];
        snprintf(private_prefix, sizeof(private_prefix), "%s/", store->app_dir);
        const bool allowed = (store->app_dir[0] && !strncmp(file, private_prefix, strlen(private_prefix))) ||
                             !strncmp(file, "/storage/emulated/0/Android/data/com.tencent.mm/", 49) ||
                             !strncmp(file, "/sdcard/Android/data/com.tencent.mm/", 37);
        return allowed && RegularFile(file) && accept(file, TypeByExtension(file));
    }
    return false;
}
} // namespace satori

// ==== change feeds ============================================================================
namespace satori {
namespace {
struct StampSink {
    RoomStamp *out;
    int count, max;
};
bool StampRow(Wcdb *db, void *stmt, void *context) {
    auto *sink = static_cast<StampSink *>(context);
    if (sink->count >= sink->max) return false;
    RoomStamp &stamp = sink->out[sink->count++];
    const char *name = WcdbText(db, stmt, 0);
    snprintf(stamp.name, sizeof(stamp.name), "%s", name ? name : "");
    stamp.modify_time = WcdbInt(db, stmt, 1);
    stamp.member_count = WcdbInt(db, stmt, 2);
    stamp.version = WcdbInt(db, stmt, 3);
    return true;
}
struct StringSink {
    char *text;
    bool ok;
};
bool MembersRow(Wcdb *db, void *stmt, void *context) {
    auto *sink = static_cast<StringSink *>(context);
    const char *members = WcdbText(db, stmt, 0);
    sink->text = strdup(members ? members : "");
    sink->ok = sink->text != nullptr;
    return false;
}
struct RevokedSink {
    RevokedRow *out;
    int count, max;
};
bool RevokedCallback(Wcdb *db, void *stmt, void *context) {
    auto *sink = static_cast<RevokedSink *>(context);
    if (sink->count >= sink->max) return false;
    RevokedRow &row = sink->out[sink->count++];
    row.id = WcdbInt(db, stmt, 0);
    const char *talker = WcdbText(db, stmt, 1);
    snprintf(row.talker, sizeof(row.talker), "%s", talker ? talker : "");
    row.create_time = WcdbInt(db, stmt, 2);
    row.is_send = static_cast<int>(WcdbInt(db, stmt, 3));
    return true;
}
struct IdSink {
    TextBuf *buffer;
};
bool FriendIdRow(Wcdb *db, void *stmt, void *context) {
    auto *sink = static_cast<IdSink *>(context);
    const char *id = WcdbText(db, stmt, 0);
    if (id && *id) {
        sink->buffer->Append(id);
        sink->buffer->Append('\n');
    }
    return true;
}
} // namespace

int StoreRoomStamps(Store *store, RoomStamp *out, int max) {
    if (!store || !store->db || !out) return -1;
    StampSink sink{out, 0, max};
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(store->db, "SELECT chatroomname, modifytime, memberCount, chatroomVersion FROM chatroom",
                              StampRow, &sink);
    pthread_mutex_unlock(&store->mutex);
    return ok ? sink.count : -1;
}

char *StoreRoomMembers(Store *store, const char *room) {
    if (!store || !store->db || !SafeSql(room)) return nullptr;
    char sql[200];
    snprintf(sql, sizeof(sql), "SELECT memberlist FROM chatroom WHERE chatroomname = '%s' LIMIT 1", room);
    StringSink sink{nullptr, false};
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(store->db, sql, MembersRow, &sink);
    pthread_mutex_unlock(&store->mutex);
    if (!ok || !sink.ok) {
        free(sink.text);
        return nullptr;
    }
    return sink.text;
}

char *StoreFriendIds(Store *store) {
    if (!store || !store->db) return nullptr;
    TextBuf buffer;
    IdSink sink{&buffer};
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(
        store->db,
        "SELECT username FROM rcontact WHERE (type & 3) = 3 AND deleteFlag = 0 AND username NOT LIKE '%@chatroom' "
        "AND username NOT LIKE 'gh\\_%' ESCAPE '\\'",
        FriendIdRow, &sink);
    pthread_mutex_unlock(&store->mutex);
    if (!ok) return nullptr;
    return buffer.Take();
}

int StoreRevoked(Store *store, long long since_ms, RevokedRow *out, int max) {
    if (!store || !store->db || !out) return -1;
    char sql[300];
    snprintf(
        sql, sizeof(sql),
        "SELECT msgId, talker, createTime, isSend FROM message WHERE (type IN (268445456, 285222674) OR (type & 65535) = 10002) "
        "AND createTime > %lld LIMIT %d",
        since_ms, max);
    RevokedSink sink{out, 0, max};
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(store->db, sql, RevokedCallback, &sink);
    pthread_mutex_unlock(&store->mutex);
    // No ORDER BY in the query: sorting by msgId would make SQLite scan the whole table instead
    // of using the createTime index. The handful of rows are put in id order here.
    for (int i = 1; i < sink.count; ++i) {
        RevokedRow row = out[i];
        int j = i - 1;
        for (; j >= 0 && out[j].id > row.id; --j) out[j + 1] = out[j];
        out[j + 1] = row;
    }
    return ok ? sink.count : -1;
}

bool StoreAuthorOf(Store *store, long long msg_id, char *out, size_t capacity) {
    if (!store || !out || !capacity) return false;
    out[0] = 0;
    for (const auto &slot : store->authors) {
        if (slot.id == msg_id && slot.user[0]) {
            snprintf(out, capacity, "%s", slot.user);
            return true;
        }
    }
    return false;
}

bool StoreFindSentImage(Store *store, const char *talker, long long since, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || !local_id) return false;
    // A real sent picture carries the CDN XML in content; a degenerate one (WeChat's own
    // pipeline rejects e.g. 1x1 images) is inserted with "<msg></msg>" and never advances
    // (status stays 5). Only a filled row counts as sent.
    char sql[300];
    snprintf(sql, sizeof(sql),
             "SELECT msgId FROM message WHERE talker = '%s' AND isSend = 1 AND type = 3 AND msgId > %lld"
             " AND length(content) > 20 ORDER BY msgId LIMIT 1",
             talker, since);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found <= 0) return false;
    *local_id = found;
    return true;
}

bool StoreFindStalledImage(Store *store, const char *talker, long long since, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || !local_id) return false;
    char sql[300];
    snprintf(sql, sizeof(sql),
             "SELECT msgId FROM message WHERE talker = '%s' AND isSend = 1 AND type = 3 AND msgId > %lld"
             " AND length(content) <= 20 ORDER BY msgId LIMIT 1",
             talker, since);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found <= 0) return false;
    *local_id = found;
    return true;
}

namespace {
struct QuoteQuery {
    QuoteRef *out;
    const char *self;
    bool found;
    int type;
    char content[16384];
    int is_send;
};
bool QuoteTargetRow(Wcdb *db, void *stmt, void *context) {
    auto *q = static_cast<QuoteQuery *>(context);
    q->out->local_id = WcdbInt(db, stmt, 0);
    q->out->svr_id = WcdbInt(db, stmt, 1);
    q->type = static_cast<int>(WcdbInt(db, stmt, 2));
    q->is_send = static_cast<int>(WcdbInt(db, stmt, 3));
    q->out->created_s = WcdbInt(db, stmt, 4) / 1000;
    const char *content = WcdbText(db, stmt, 5);
    snprintf(q->content, sizeof(q->content), "%s", content ? content : "");
    q->found = true;
    return false;
}
void Summary(int type, const char *body, char *out, size_t capacity) {
    const int low = type & 0xFFFF;
    const char *label = nullptr;
    if (low == 1) {
        snprintf(out, capacity, "%s", body);
        return;
    }
    if (low == 3)
        label = "[图片]";
    else if (low == 34)
        label = "[语音]";
    else if (low == 43 || low == 62)
        label = "[视频]";
    else if (low == 47)
        label = "[动画表情]";
    else if (low == 48)
        label = "[位置]";
    else if (low == 42)
        label = "[名片]";
    else if (low == 49) {
        XmlSlice appmsg;
        char kind[16] = {}, title[512] = {};
        const XmlSlice document = XmlDocument(body);
        if (XmlPath(document, "msg/appmsg", &appmsg)) {
            XmlGetText(appmsg, "type", kind, sizeof(kind));
            XmlGetText(appmsg, "title", title, sizeof(title));
        }
        if (!*title)
            label = "[消息]";
        else if (!strcmp(kind, "6")) {
            snprintf(out, capacity, "[文件] %s", title);
            return;
        } else if (!strcmp(kind, "57")) {
            snprintf(out, capacity, "%s", title);
            return;
        } else {
            snprintf(out, capacity, "[链接] %s", title);
            return;
        }
    }
    snprintf(out, capacity, "%s", label ? label : "[消息]");
}
} // namespace

bool StoreQuoteTarget(Store *store, const char *talker, const char *id, QuoteRef *out) {
    if (!store || !store->db || !SafeSql(talker) || !id || !*id || !out || strlen(id) > 20) return false;
    for (const char *p = id; *p; ++p)
        if (*p < '0' || *p > '9') return false;
    *out = {};
    auto *query = static_cast<QuoteQuery *>(calloc(1, sizeof(QuoteQuery)));
    if (!query) return false;
    query->out = out;
    char sql[400];
    snprintf(
        sql, sizeof(sql),
        "SELECT msgId, msgSvrId, type, isSend, createTime, content FROM message WHERE talker = '%s' AND (msgId = %s OR msgSvrId = %s) LIMIT 1",
        talker, id, id);
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, QuoteTargetRow, query);
    pthread_mutex_unlock(&store->mutex);
    bool ok = query->found && out->svr_id > 0;
    if (ok) {
        snprintf(out->talker, sizeof(out->talker), "%s", talker);
        out->row_type = query->type;
        const char *body = query->content;
        const bool group = strstr(talker, "@chatroom") != nullptr;
        if (query->is_send == 1) {
            snprintf(out->sender, sizeof(out->sender), "%s", StoreSelfId(store));
        } else if (group) {
            // A group message reads "wxid:\nbody".
            const char *colon = strstr(body, ":\n");
            if (colon && static_cast<size_t>(colon - body) < sizeof(out->sender)) {
                memcpy(out->sender, body, static_cast<size_t>(colon - body));
                out->sender[colon - body] = 0;
                body = colon + 2;
            }
        } else {
            snprintf(out->sender, sizeof(out->sender), "%s", talker);
        }
        if (!*out->sender)
            ok = false;
        else
            Summary(query->type, body, out->text, sizeof(out->text));
    }
    free(query);
    return ok;
}

bool StoreFindSentFile(Store *store, const char *talker, long long since, const char *title, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || since < 0 || !title || !*title || !local_id) return false;
    char sql[384];
    const int length = snprintf(sql, sizeof(sql),
                                "SELECT msgId,content FROM message WHERE rowid > %lld AND talker = '%s' AND isSend = 1 "
                                "AND (type & 65535) = 49 ORDER BY rowid",
                                since, talker);
    if (length <= 0 || length >= static_cast<int>(sizeof(sql))) return false;
    struct Match {
        const char *title;
        long long id;
    } match{title, 0};
    auto find = [](Wcdb *db, void *stmt, void *context) {
        auto &expected = *static_cast<Match *>(context);
        const char *body = WcdbText(db, stmt, 1);
        if (!body) return true;
        XmlSlice app;
        char kind[16], name[512];
        if ((!XmlPath(XmlDocument(body), "msg/appmsg", &app) && !XmlChild(XmlDocument(body), "appmsg", &app)) ||
            !XmlGetText(app, "type", kind, sizeof(kind)) || strcmp(kind, "6") ||
            !XmlGetText(app, "title", name, sizeof(name)) || strcmp(name, expected.title))
            return true;
        expected.id = WcdbInt(db, stmt, 0);
        return false;
    };
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, find, &match);
    pthread_mutex_unlock(&store->mutex);
    if (match.id <= 0) return false;
    *local_id = match.id;
    return true;
}

bool StoreFindSentVideo(Store *store, const char *talker, long long since, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || !local_id) return false;
    char sql[300];
    snprintf(
        sql, sizeof(sql),
        "SELECT msgId FROM message WHERE talker = '%s' AND isSend = 1 AND type = 43 AND msgId > %lld ORDER BY msgId LIMIT 1",
        talker, since);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found <= 0) return false;
    *local_id = found;
    return true;
}

bool StoreFindSentVoice(Store *store, const char *talker, long long since, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || !local_id) return false;
    char sql[300];
    snprintf(
        sql, sizeof(sql),
        "SELECT msgId FROM message WHERE talker = '%s' AND isSend = 1 AND type = 34 AND msgId > %lld ORDER BY msgId LIMIT 1",
        talker, since);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found <= 0) return false;
    *local_id = found;
    return true;
}

bool StoreFindSentRecord(Store *store, const char *talker, long long since, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || !local_id) return false;
    char sql[360];
    snprintf(
        sql, sizeof(sql),
        "SELECT msgId FROM message WHERE talker = '%s' AND isSend = 1 AND msgId > %lld AND content LIKE '%%<type>19</type>%%' ORDER BY msgId LIMIT 1",
        talker, since);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found <= 0) return false;
    *local_id = found;
    return true;
}

bool StoreFindSentQuote(Store *store, const char *talker, long long since, long long *local_id) {
    if (!store || !store->db || !SafeSql(talker) || !local_id) return false;
    char sql[300];
    snprintf(
        sql, sizeof(sql),
        "SELECT msgId FROM message WHERE talker = '%s' AND isSend = 1 AND type = 822083633 AND msgId > %lld ORDER BY msgId LIMIT 1",
        talker, since);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found <= 0) return false;
    *local_id = found;
    return true;
}

bool StoreSentStatus(Store *store, long long local_id, int *status) {
    if (!store || !store->db || !status || local_id <= 0) return false;
    char sql[200];
    snprintf(sql, sizeof(sql), "SELECT status + 1000 FROM message WHERE msgId = %lld AND isSend = 1", local_id);
    long long found = 0;
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(store->db, sql, LocalIdRow, &found);
    pthread_mutex_unlock(&store->mutex);
    if (found < 1000) return false; // no row (LocalIdRow leaves 0)
    *status = static_cast<int>(found - 1000);
    return true;
}

cJSON *StoreUserObject(Store *store, const char *id) { return MemberUser(store, id); }

cJSON *StoreGuildObject(Store *store, const char *id) {
    cJSON *guild = OneContact(store, id, 0);
    if (guild) return guild;
    guild = cJSON_CreateObject();
    if (guild) cJSON_AddStringToObject(guild, "id", id ? id : "");
    return guild;
}

// ---- conversations, contacts, notices and requests -------------------------------------------
namespace {
struct ConversationContext {
    cJSON *data;
    int rows;
    int limit;
};

bool ConversationRow(Wcdb *db, void *stmt, void *raw) {
    auto *context = static_cast<ConversationContext *>(raw);
    if (context->rows > context->limit) return false;
    const char *username = WcdbText(db, stmt, 0);
    const char *remark = WcdbText(db, stmt, 12);
    const char *alias = WcdbText(db, stmt, 13);
    const char *nickname = WcdbText(db, stmt, 14);
    cJSON *item = cJSON_CreateObject();
    if (!item) return false;
    cJSON_AddStringToObject(item, "id", username ? username : "");
    cJSON_AddNumberToObject(item, "type", username && strstr(username, "@chatroom") ? 0 : 1);
    const char *name = ContactName(alias, remark, nickname);
    if (name && *name) cJSON_AddStringToObject(item, "name", name);
    cJSON_AddNumberToObject(item, "unread", static_cast<double>(WcdbInt(db, stmt, 1)));
    cJSON_AddNumberToObject(item, "chatmode", static_cast<double>(WcdbInt(db, stmt, 2)));
    cJSON_AddNumberToObject(item, "status", static_cast<double>(WcdbInt(db, stmt, 3)));
    cJSON_AddNumberToObject(item, "is_send", static_cast<double>(WcdbInt(db, stmt, 4)));
    cJSON_AddNumberToObject(item, "updated_at", static_cast<double>(WcdbInt(db, stmt, 5)));
    cJSON_AddNumberToObject(item, "msg_type", static_cast<double>(WcdbInt(db, stmt, 6)));
    const char *digest = WcdbText(db, stmt, 8);
    if (digest && *digest) cJSON_AddStringToObject(item, "digest", digest);
    const char *digest_user = WcdbText(db, stmt, 9);
    if (digest_user && *digest_user) cJSON_AddStringToObject(item, "digest_user", digest_user);
    cJSON_AddNumberToObject(item, "at_count", static_cast<double>(WcdbInt(db, stmt, 10)));
    cJSON_AddNumberToObject(item, "unread_mute", static_cast<double>(WcdbInt(db, stmt, 11)));
    cJSON_AddItemToArray(context->data, item);
    ++context->rows;
    return context->rows <= context->limit;
}

bool PendingFriendRow(Wcdb *db, void *stmt, void *raw) {
    auto *context = static_cast<cJSON **>(raw);
    const char *talker = WcdbText(db, stmt, 0);
    const char *display = WcdbText(db, stmt, 1);
    const char *created = WcdbText(db, stmt, 3);
    const char *scene = WcdbText(db, stmt, 4);
    const char *xml = WcdbText(db, stmt, 6);
    const char *verify = WcdbText(db, stmt, 7);
    const char *verify_name = WcdbText(db, stmt, 8);
    char content[2048] = {}, name[256] = {};
    if (xml && *xml) {
        XmlSlice root = XmlDocument(xml);
        XmlGetAttribute(root, "msg", "content", content, sizeof(content));
        XmlGetAttribute(root, "msg", "fromnickname", name, sizeof(name));
    }
    if (!*content && verify) snprintf(content, sizeof(content), "%s", verify);
    if (!*name && display) snprintf(name, sizeof(name), "%s", display);
    if (!*name && verify_name) snprintf(name, sizeof(name), "%s", verify_name);
    cJSON *item = cJSON_CreateObject();
    if (!item) return false;
    cJSON_AddStringToObject(item, "kind", "friend");
    cJSON_AddStringToObject(item, "id", talker ? talker : "");
    cJSON *user = cJSON_AddObjectToObject(item, "user");
    if (user) {
        cJSON_AddStringToObject(user, "id", talker ? talker : "");
        if (*name) cJSON_AddStringToObject(user, "name", name);
    }
    if (*name) cJSON_AddStringToObject(item, "name", name);
    if (*content) cJSON_AddStringToObject(item, "content", content);
    if (created) cJSON_AddNumberToObject(item, "created_at", static_cast<double>(atoll(created)));
    if (scene) cJSON_AddNumberToObject(item, "scene", static_cast<double>(atoll(scene)));
    cJSON_AddItemToArray(*context, item);
    return true;
}

bool PendingGuildRow(Wcdb *db, void *stmt, void *raw) {
    auto *context = static_cast<cJSON **>(raw);
    const char *xml = WcdbText(db, stmt, 0);
    const char *talker = WcdbText(db, stmt, 2);
    const char *svr = WcdbText(db, stmt, 3);
    const char *created = WcdbText(db, stmt, 5);
    const char *room = WcdbText(db, stmt, 6);
    char from[128] = {}, from_name[256] = {}, content[2048] = {};
    if (xml && *xml) {
        XmlSlice root = XmlDocument(xml);
        XmlGetAttribute(root, "msg", "fromusername", from, sizeof(from));
        XmlGetAttribute(root, "msg", "fromnickname", from_name, sizeof(from_name));
        XmlGetAttribute(root, "msg", "content", content, sizeof(content));
    }
    if (!*from && talker) snprintf(from, sizeof(from), "%s", talker);
    cJSON *item = cJSON_CreateObject();
    if (!item) return false;
    cJSON_AddStringToObject(item, "kind", "guild");
    if (svr && *svr && strcmp(svr, "0"))
        cJSON_AddStringToObject(item, "id", svr);
    else
        cJSON_AddStringToObject(item, "id", talker ? talker : "");
    cJSON *user = cJSON_AddObjectToObject(item, "user");
    if (user) {
        cJSON_AddStringToObject(user, "id", from);
        if (*from_name) cJSON_AddStringToObject(user, "name", from_name);
    }
    if (*from_name) cJSON_AddStringToObject(item, "name", from_name);
    if (*content) cJSON_AddStringToObject(item, "content", content);
    if (created) cJSON_AddNumberToObject(item, "created_at", static_cast<double>(atoll(created)));
    if (room && *room) {
        cJSON *guild = cJSON_AddObjectToObject(item, "guild");
        if (guild) cJSON_AddStringToObject(guild, "id", room);
    }
    cJSON_AddItemToArray(*context, item);
    return true;
}
} // namespace

cJSON *StoreConversationList(Store *store, const char *next, int limit) {
    if (!store || !store->db) return nullptr;
    long long offset = 0;
    if (next && *next) {
        char *end = nullptr;
        offset = strtoll(next, &end, 10);
        if (!end || *end || offset < 0) return nullptr;
    }
    if (limit < 1) limit = 50;
    if (limit > 100) limit = 100;
    char sql[900];
    snprintf(sql, sizeof(sql),
             "SELECT c.username, c.unReadCount, c.chatmode, c.status, c.isSend, c.conversationTime, c.msgType, "
             "c.flag, c.digest, c.digestUser, c.atCount, c.unReadMuteCount, r.conRemark, r.alias, r.nickname "
             "FROM rconversation c LEFT JOIN rcontact r ON r.username = c.username "
             "ORDER BY c.conversationTime DESC LIMIT %d OFFSET %lld",
             limit + 1, offset);
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    ConversationContext context{data, 0, limit};
    pthread_mutex_lock(&store->mutex);
    const bool ok = WcdbQuery(store->db, sql, ConversationRow, &context);
    pthread_mutex_unlock(&store->mutex);
    if (!ok) {
        cJSON_Delete(result);
        return nullptr;
    }
    if (context.rows > limit) {
        cJSON_DeleteItemFromArray(data, cJSON_GetArraySize(data) - 1);
        char token[32];
        snprintf(token, sizeof(token), "%lld", offset + limit);
        cJSON_AddStringToObject(result, "next", token);
    }
    return result;
}

cJSON *StoreContactSearch(Store *store, const char *query, int limit) {
    if (!store || !store->db || !query || !*query || strlen(query) > 120) return nullptr;
    if (limit < 1) limit = 30;
    if (limit > 60) limit = 60;
    char pattern[320];
    if (!SqlLike(query, pattern, sizeof(pattern))) return nullptr;
    char sql[1000];
    snprintf(sql, sizeof(sql),
             "SELECT username, alias, conRemark, nickname, rowid FROM rcontact WHERE deleteFlag = 0 AND "
             "(nickname LIKE '%%%s%%' ESCAPE '\\' OR conRemark LIKE '%%%s%%' ESCAPE '\\' OR alias LIKE '%%%s%%' "
             "ESCAPE '\\' OR username LIKE '%%%s%%' ESCAPE '\\') ORDER BY rowid LIMIT %d",
             pattern, pattern, pattern, pattern, limit + 1);
    pthread_mutex_lock(&store->mutex);
    cJSON *result = ContactList(store, sql, 1, limit);
    pthread_mutex_unlock(&store->mutex);
    return result;
}

cJSON *StoreGuildAnnouncement(Store *store, const char *guild_id) {
    if (!store || !store->db || !SafeSql(guild_id)) return nullptr;
    struct Context {
        cJSON *object;
    } context{nullptr};
    char sql[300];
    snprintf(sql, sizeof(sql),
             "SELECT chatroomnotice, xmlChatroomnotice, chatroomnoticePublishTime, chatroomnoticeEditor, "
             "chatroomNoticeNew FROM chatroom WHERE chatroomname = '%s' LIMIT 1",
             guild_id);
    pthread_mutex_lock(&store->mutex);
    WcdbQuery(
        store->db, sql,
        [](Wcdb *db, void *stmt, void *raw) -> bool {
            auto *ctx = static_cast<Context *>(raw);
            cJSON *result = cJSON_CreateObject();
            if (!result) return false;
            const char *text = WcdbText(db, stmt, 0);
            const char *xml = WcdbText(db, stmt, 1);
            if (text && *text) cJSON_AddStringToObject(result, "text", text);
            if (xml && *xml) cJSON_AddStringToObject(result, "xml", xml);
            cJSON_AddNumberToObject(result, "published_at", static_cast<double>(WcdbInt(db, stmt, 2)));
            const char *editor = WcdbText(db, stmt, 3);
            if (editor && *editor) cJSON_AddStringToObject(result, "editor", editor);
            cJSON_AddBoolToObject(result, "is_new", WcdbInt(db, stmt, 4) != 0);
            ctx->object = result;
            return false;
        },
        &context);
    pthread_mutex_unlock(&store->mutex);
    if (context.object) cJSON_AddStringToObject(context.object, "guild_id", guild_id);
    return context.object;
}

cJSON *StoreRequestList(Store *store, const char *kind, int limit) {
    if (!store || !store->db) return nullptr;
    const bool all = !kind || !*kind || !strcmp(kind, "all");
    const bool friends = all || !strcmp(kind, "friend");
    const bool guilds = all || !strcmp(kind, "guild");
    if (!friends && !guilds) return nullptr;
    if (limit < 1) limit = 20;
    if (limit > 100) limit = 100;
    cJSON *result = cJSON_CreateObject();
    cJSON *data = cJSON_CreateArray();
    if (!result || !data) {
        cJSON_Delete(result);
        cJSON_Delete(data);
        return nullptr;
    }
    cJSON_AddItemToObject(result, "data", data);
    if (friends) {
        char sql[360];
        snprintf(sql, sizeof(sql),
                 "SELECT talker, displayName, state, lastModifiedTime, addScene, fmsgType, fmsgContent, "
                 "contentVerifyContent, contentNickname FROM fmessage_conversation "
                 "WHERE state = 1 AND fmsgIsSend = 0 ORDER BY lastModifiedTime DESC LIMIT %d",
                 limit);
        pthread_mutex_lock(&store->mutex);
        WcdbQuery(store->db, sql, PendingFriendRow, &data);
        pthread_mutex_unlock(&store->mutex);
    }
    if (guilds) {
        char sql[360];
        snprintf(sql, sizeof(sql),
                 "SELECT msgContent, isSend, talker, svrId, type, createTime, chatroomName FROM fmessage_msginfo "
                 "WHERE chatroomName != '' AND isSend = 0 ORDER BY createTime DESC LIMIT %d",
                 limit);
        pthread_mutex_lock(&store->mutex);
        WcdbQuery(store->db, sql, PendingGuildRow, &data);
        pthread_mutex_unlock(&store->mutex);
    }
    return result;
}

} // namespace satori
