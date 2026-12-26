#include "zygisk.hpp"
#include "server.h"
#include "protocol.h"
#include "wx_account.h"
#include "wx_adapter.h"
#include "wx_backend.h"
#include "wx_capabilities.h"
#include "wx_keepalive.h"
#include "wx_key.h"
#include "wx_live.h"
#include "wx_store.h"
#include "wx_media.h"
#include "wx_pat.h"
#include "media.h"
#include "wx_paths.h"
#include "wx_send.h"
#include "stealth.h"
#include "version.h"
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {
satori::Config g_config;
satori::EventBus *g_bus = nullptr;
char g_data_dir[256] = {};
constexpr unsigned kAccountIntervalMs = 3000;
constexpr char kHostPackage[] = "com.tencent.mm";
constexpr char kPrimaryData[] = "/data/user/0/com.tencent.mm";
constexpr char kPrimaryDataAlias[] = "/data/data/com.tencent.mm";

// A stop request doesn't release ownership of the listener: only the worker can do that.
// The gate waits for that handoff before resetting the server's stop pipe and restarting.
pthread_mutex_t g_gate_mu = PTHREAD_MUTEX_INITIALIZER;
bool g_aux_started = false;
bool g_serving = false;
unsigned g_server_epoch = 0;

bool Matches(JNIEnv *env, jstring value, const char *expected, const char *alias = nullptr) {
    if (!value || env->ExceptionCheck()) return false;
    const char *text = env->GetStringUTFChars(value, nullptr);
    if (!text) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return false;
    }
    const bool matches = !strcmp(text, expected) || (alias && !strcmp(text, alias));
    env->ReleaseStringUTFChars(value, text);
    return matches;
}

bool OwnsPrimaryData(jint uid) {
    struct stat st{};
    return lstat(kPrimaryData, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == static_cast<uid_t>(uid);
}

bool ReadModuleConfig(zygisk::Api *api) {
    const int dir = api->getModuleDir();
    if (dir < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "startup: Zygisk did not supply the module directory");
        return false;
    }
    const int fd = openat(dir, "satori-wx.conf", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    const int error = errno;
    close(dir);
    if (fd < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "startup: cannot open satori-wx.conf: %s", strerror(error));
        return false;
    }
    struct stat st{};
    const bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && satori::ReadConfig(fd, &g_config);
    close(fd);
    if (!valid) __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "startup: satori-wx.conf is invalid or unreadable");
    return valid;
}

bool ReadEnabled(const char *dir) {
    if (!dir || !*dir) return true;
    char path[320];
    satori::StorePath(path, sizeof(path), dir, "enabled");
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true; // fresh installs have no flag: enabled
    char byte = 0;
    const ssize_t n = read(fd, &byte, 1);
    close(fd);
    if (n <= 0) return true;
    return byte != '0';
}

// Adds backend-specific fields to /v1/internal/status and /v1/internal/capabilities: the
// sender's state and counters, plus (for capabilities) the methods WeChat cannot express.
void AddBackendStatus(cJSON *object, bool capabilities) {
    // The cached state only: the keeper probes on its own thread (after a login, on a retry schedule,
    // on the heartbeat, and when KeepaliveStatus below asks it to), never on this one.
    satori::SendStatus status{};
    satori::SendStatusGet(&status);
    cJSON *send = cJSON_CreateObject();
    if (send) {
        cJSON_AddItemToObject(object, "send", send);
        cJSON_AddBoolToObject(send, "ready", status.ready);
        cJSON_AddBoolToObject(send, "resolved", status.resolved);
        cJSON_AddBoolToObject(send, "dispatcher", status.dispatcher);
        // ready: it can send. waiting: classes found, network not up yet. incompatible: this WeChat build
        // lacks what the sender reflects on (WeChat is obfuscated and renames them between releases).
        cJSON_AddStringToObject(send, "state",
                                status.state == satori::kSendReady          ? "ready"
                                : status.state == satori::kSendWaiting      ? "waiting"
                                : status.state == satori::kSendIncompatible ? "incompatible"
                                                                            : "unknown");
        if (status.state_detail[0]) cJSON_AddStringToObject(send, "detail", status.state_detail);
        if (status.resolved) cJSON_AddNumberToObject(send, "resolve_us", static_cast<double>(status.resolve_us));
        if (status.names[0]) cJSON_AddStringToObject(send, "names", status.names);
        cJSON_AddNumberToObject(send, "sent", static_cast<double>(status.sent));
        cJSON_AddNumberToObject(send, "failed", static_cast<double>(status.failed));
        cJSON_AddNumberToObject(send, "rejected", static_cast<double>(status.rejected));
        cJSON_AddNumberToObject(send, "recalled", static_cast<double>(status.recalled));
        cJSON_AddNumberToObject(send, "media", static_cast<double>(status.media));
        if (status.last_age_ms >= 0) {
            cJSON_AddNumberToObject(send, "last_age_ms", static_cast<double>(status.last_age_ms));
            cJSON_AddBoolToObject(send, "last_ok", status.last_ok);
            cJSON_AddStringToObject(send, "last_target", status.last_target);
            cJSON_AddNumberToObject(send, "last_net_id", static_cast<double>(status.last_net_id));
            cJSON_AddNumberToObject(send, "last_local_id", static_cast<double>(status.last_local_id));
            if (status.last_error[0]) cJSON_AddStringToObject(send, "last_error", status.last_error);
        }
    }
    satori::LiveStats live{};
    satori::LiveStatsGet(&live);
    cJSON *events = cJSON_CreateObject();
    if (events) {
        cJSON_AddItemToObject(object, "events", events);
        cJSON_AddBoolToObject(events, "open", live.open);
        cJSON_AddBoolToObject(events, "watching", live.watching);
        cJSON_AddNumberToObject(events, "wakes", static_cast<double>(live.wakes));
        cJSON_AddNumberToObject(events, "emitted", static_cast<double>(live.emitted));
        cJSON_AddNumberToObject(events, "skipped", static_cast<double>(live.skipped));
        cJSON_AddNumberToObject(events, "dropped", static_cast<double>(live.dropped));
    }
    satori::KeepaliveStatus(object);
    satori::StealthStatus(object);
    if (!capabilities) return;
    // The vocabulary shared with satori-qq's internal/capabilities (adapter, version, platform,
    // standard_methods, unsupported, event_types, message_elements, limits): acumen negotiates
    // on it instead of guessing from the adapter's name. standard_methods is added by the server
    // from login.features; `unsupported` below is the standard methods WeChat has no concept for.
    cJSON_AddStringToObject(object, "contract", "satori-link/v1");
    cJSON_AddStringToObject(object, "adapter", "satori-wx");
    cJSON_AddStringToObject(object, "version", SATORI_WX_VERSION);
    cJSON_AddStringToObject(object, "platform", "wechat");
    cJSON *profile = cJSON_CreateObject();
    if (profile) {
        cJSON_AddItemToObject(object, "platform_profile", profile);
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
        cJSON_AddStringToObject(profile, "self_chat", "filehelper");
    }
    // The events this backend can raise, so a client can tell "nothing happened" from "cannot".
    static const char *const kEvents[] = {
        "message-created",      "message-deleted", "guild-added",    "guild-removed",  "guild-member-added",
        "guild-member-removed", "friend-added",    "friend-removed", "friend-request", "guild-request",
        "login-added",          "login-updated",   "login-removed",
    };
    cJSON *event_names = cJSON_CreateArray();
    if (event_names) {
        cJSON_AddItemToObject(object, "event_types", event_names);
        for (const char *name : kEvents) cJSON_AddItemToArray(event_names, cJSON_CreateString(name));
    }
    // What message.create understands, so a client can pick its elements without trial and error:
    // each media element is its own WeChat message; a <video> that is not an MP4 or an <audio> that
    // WeChat cannot play as a voice message goes out as a file (the returned Message says so).
    static const char *const kElements[] = {"text",  "at",  "a",     "br",    "p",   "message",
                                            "quote", "img", "video", "audio", "file"};
    cJSON *elements = cJSON_CreateArray();
    if (elements) {
        cJSON_AddItemToObject(object, "message_elements", elements);
        for (const char *name : kElements) cJSON_AddItemToArray(elements, cJSON_CreateString(name));
    }
    // Contract v1 aliases keep capability negotiation data-shaped and platform-neutral.
    size_t feature_count = 0;
    const char *const *features = satori::WeChatFeatures(&feature_count);
    cJSON *methods = cJSON_CreateArray();
    cJSON *contract_events = cJSON_CreateArray();
    cJSON *contract_elements = cJSON_CreateArray();
    if (methods) {
        cJSON_AddItemToObject(object, "methods", methods);
        for (size_t i = 0; i < feature_count; ++i)
            if (strcmp(features[i], "guild.plain")) cJSON_AddItemToArray(methods, cJSON_CreateString(features[i]));
    }
    if (contract_events) {
        cJSON_AddItemToObject(object, "events", contract_events);
        for (const char *name : kEvents) cJSON_AddItemToArray(contract_events, cJSON_CreateString(name));
    }
    if (contract_elements) {
        cJSON_AddItemToObject(object, "elements", contract_elements);
        for (const char *name : kElements) cJSON_AddItemToArray(contract_elements, cJSON_CreateString(name));
    }
    cJSON *limits = cJSON_CreateObject();
    if (limits) {
        cJSON_AddItemToObject(object, "limits", limits);
        cJSON_AddNumberToObject(limits, "upload_bytes",
                                static_cast<double>(1ull << 30)); // upload.create, streamed to disk
        cJSON_AddNumberToObject(limits, "inline_media_bytes",
                                static_cast<double>(12u << 20)); // data: / base64:// non-picture media
        cJSON_AddNumberToObject(limits, "inline_image_bytes", static_cast<double>(8u << 20));
        cJSON_AddNumberToObject(limits, "messages_per_request", 16); // <message> parts
        cJSON_AddNumberToObject(limits, "message_elements", 8);
        cJSON_AddNumberToObject(limits, "media_per_message", 8);
        cJSON_AddNumberToObject(limits, "images_per_message", 4);
        cJSON_AddNumberToObject(limits, "voice_max_seconds", 60); // longer <audio> goes out as a file
        cJSON_AddNumberToObject(limits, "upload_ttl_seconds", 300);
        cJSON_AddNumberToObject(limits, "send_timeout_ms", 12000);
    }
    // The internal/* routes, named like satori-qq's `actions` so a client checks one list on both.
    static const char *const kActions[] = {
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
    };
    cJSON *actions = cJSON_CreateArray();
    if (actions) {
        cJSON_AddItemToObject(object, "actions", actions);
        for (const char *name : kActions) cJSON_AddItemToArray(actions, cJSON_CreateString(name));
    }
    size_t unsupported_count = 0;
    const char *const *unsupported = satori::WeChatUnsupported(&unsupported_count);
    cJSON *removed = cJSON_CreateArray();
    if (!removed) return;
    cJSON_AddItemToObject(object, "unsupported", removed);
    for (size_t i = 0; i < unsupported_count; ++i) cJSON_AddItemToArray(removed, cJSON_CreateString(unsupported[i]));
}

void *Serve(void *) {
    satori::StealthNameCurrentThread();
    const int listener = satori::Listen(g_config);
    if (listener < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "listen failed: %s", strerror(errno));
    } else {
        __android_log_print(ANDROID_LOG_INFO, "SatoriWx", "native Satori listening at 127.0.0.1:%u", g_config.port);
        satori::Run(listener, g_config, g_bus, satori::WeChatBackend());
    }
    pthread_mutex_lock(&g_gate_mu);
    g_serving = false;
    pthread_mutex_unlock(&g_gate_mu);
    return nullptr;
}

void *WatchAccount(void *) {
    satori::StealthNameCurrentThread();
    satori::Adapter *adapter = satori::CreateAdapter(g_data_dir, g_bus);
    if (!adapter) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "account adapter not started");
        return nullptr;
    }
    unsigned last_epoch = 0;
    for (;;) {
        if (satori::ModuleEnabled() && satori::ServerReady()) {
            pthread_mutex_lock(&g_gate_mu);
            const unsigned epoch = g_server_epoch;
            pthread_mutex_unlock(&g_gate_mu);
            if (epoch != last_epoch) {
                satori::AdapterReset(adapter); // publish login-added into the new, empty hub
                last_epoch = epoch;
            }
            // The login snapshot in WeChat's preferences has no avatar. The store already
            // caches contact head-images, so hand the adapter that URL when it is available;
            // a login-updated event follows if it only becomes known after the first scan.
            char avatar[512] = {};
            satori::Account identity;
            if (satori::ReadAccount(g_data_dir, &identity) && identity.exists) {
                satori::Store *store = satori::LiveStore();
                if (store) satori::StoreAvatar(store, identity.wxid, avatar, sizeof(avatar));
            }
            if (!satori::AdapterRefresh(adapter, avatar))
                __android_log_print(ANDROID_LOG_WARN, "SatoriWx", "account prefs unavailable; keeping last snapshot");
        }
        const timespec delay{kAccountIntervalMs / 1000, static_cast<long>(kAccountIntervalMs % 1000) * 1000000};
        nanosleep(&delay, nullptr);
    }
}

// Creates the parts the server needs (event bus, account watcher, live message store) once.
bool StartAux() {
    if (g_aux_started) return g_bus != nullptr;
    g_bus = satori::CreateBus();
    if (!g_bus) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "event bus allocation failed");
        return false;
    }
    g_aux_started = true;
    pthread_t account;
    const int error = pthread_create(&account, nullptr, WatchAccount, nullptr);
    if (error)
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "account thread creation failed: %s", strerror(error));
    else
        pthread_detach(account);
    if (!satori::StartLiveStore(g_data_dir, g_bus, 1))
        __android_log_print(ANDROID_LOG_WARN, "SatoriWx", "live message store not started");
    return true;
}

void StartServing() {
    pthread_mutex_lock(&g_gate_mu);
    if (g_serving) {
        pthread_mutex_unlock(&g_gate_mu);
        return;
    }
    if (!StartAux()) {
        pthread_mutex_unlock(&g_gate_mu);
        return;
    }
    satori::Begin();
    g_serving = true;
    pthread_t server;
    const int error = pthread_create(&server, nullptr, Serve, nullptr);
    if (error) {
        g_serving = false;
        __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "server thread creation failed: %s", strerror(error));
    } else {
        ++g_server_epoch;
        pthread_detach(server);
    }
    pthread_mutex_unlock(&g_gate_mu);
}

void *Gate(void *) {
    satori::StealthNameCurrentThread();
    bool last = satori::ModuleEnabled();
    unsigned retry_in = 5;
    for (;;) {
        const timespec delay{1, 0};
        nanosleep(&delay, nullptr);
        const bool now = ReadEnabled(g_data_dir);
        if (now != last) {
            last = now;
            satori::SetModuleEnabled(now);
            satori::KeepaliveSetEnabled(now);
            __android_log_print(ANDROID_LOG_INFO, "SatoriWx", "master switch -> %s", now ? "on" : "off");
            if (!now) satori::Stop();
            retry_in = 1;
        }
        if (now && --retry_in == 0) {
            StartServing();
            retry_in = 5;
        }
    }
    return nullptr;
}

class WxServerModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
    }
    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        configured_ = false;
        if (!args || !Matches(env_, args->nice_name, kHostPackage)) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        // Only the primary user's application may receive the token. If the loader does not
        // supply a canonical data path, verify ownership of the installed app's directory instead.
        // The loader enforces its own policy. PROCESS_ON_DENYLIST reports membership, not
        // whether enforcement is enabled; an allowed callback must not be discarded for it.
        const char *skip = nullptr;
        if (args->uid < 10000 || args->uid >= 20000 || (args->is_child_zygote && *args->is_child_zygote))
            skip = "not the primary-user WeChat app process";
        else if (!Matches(env_, args->app_data_dir, kPrimaryData, kPrimaryDataAlias) && !OwnsPrimaryData(args->uid))
            skip = "cannot verify the primary WeChat data directory";
        if (skip) {
            __android_log_print(ANDROID_LOG_WARN, "SatoriWx", "startup: %s", skip);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        // Only the config needs the pre-specialization Zygisk API. No worker or hook runs here.
        configured_ = ReadModuleConfig(api_);
        if (!configured_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }
    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        if (!configured_) return;
        JavaVM *vm = nullptr;
        if (env_->GetJavaVM(&vm) != JNI_OK || !vm) {
            __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "GetJavaVM failed; server disabled");
            return;
        }
        __android_log_print(ANDROID_LOG_INFO, "SatoriWx", "startup: WeChat main process accepted");
        strcpy(g_data_dir, kPrimaryData);
        if (!satori::EnsureStoreDir(g_data_dir))
            __android_log_print(ANDROID_LOG_WARN, "SatoriWx", "state directory not available yet");
        // 清掉旧版本留在 files/ 下的名字（satori-wx*）：这一步以前只在测试里跑，
        // 宿主目录里因此一直留着「这里装过什么」。只删自己的名字，不动宿主的东西。
        const int legacy = satori::MigrateLegacy(g_data_dir);
        if (legacy > 0)
            __android_log_print(ANDROID_LOG_INFO, "SatoriWx", "removed %d legacy footprint entries", legacy);
        // 痕迹收敛在服务器起来之前做：清环境、收窄自身 RWX、记住数据目录供自检。
        satori::StealthInit(g_data_dir);
        char temp_dir[300];
        satori::StorePath(temp_dir, sizeof(temp_dir), g_data_dir, "tmp");
        satori::SetTempDir(temp_dir);
        satori::MediaSetSecret(g_config.token);
        satori::SetMediaResolver(satori::WeChatMediaResolver);
        satori::SetStatusProvider(AddBackendStatus);
        satori::SetPatProvider(satori::PatDispatch);
        satori::SendInit(vm);
        // Key capture is installed even while switched off: WeChat registers its SQLCipher key
        // during startup, and enabling later must not wait for the next process restart.
        satori::KeyCaptureStart(vm, g_data_dir);
        const bool enabled = ReadEnabled(g_data_dir);
        satori::SetModuleEnabled(enabled);
        // The keeper always starts: when disabled it runs one shutdown pass, cancels any leftover
        // entry, releases the locks and publishes {"enabled":false} in the state file.
        satori::KeepaliveStart(vm, g_config, g_data_dir, 0, enabled);
        if (enabled) StartServing();
        pthread_t gate;
        const int error = pthread_create(&gate, nullptr, Gate, nullptr);
        if (error)
            __android_log_print(ANDROID_LOG_ERROR, "SatoriWx", "gate thread creation failed: %s", strerror(error));
        else
            pthread_detach(gate);
    }
    void preServerSpecialize(zygisk::ServerSpecializeArgs *) override {
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool configured_ = false;
};
} // namespace
REGISTER_ZYGISK_MODULE(WxServerModule)
