// Hot-load entry for on-device development (never part of the module ZIP).
//
// The Zygisk module's .so is pinned by Zygisk Next at boot, so a rebuilt module only runs
// after a phone restart. This file builds the same server, backend and sender into a second
// library that `tools/dev/inject.c` dlopen()s into the running WeChat main process; it then
// listens on its own loopback port (dev.conf next to the library) with the production token, so
// the exact same HTTP calls exercise the new code without restarting anything.
//
// Started here, as a separate instance: the keeper (notification, wake lock, state file) with its
// own ids so it never fights the pinned module's. Not started: key capture (the pinned module
// already wrote key.log, which the live store reads).
#include "protocol.h"
#include "server.h"
#include "media.h"
#include "wx_adapter.h"
#include "wx_backend.h"
#include "wx_live.h"
#include "wx_media.h"
#include "wx_keepalive.h"
#include "wx_pat.h"
#include "wx_send.h"
#include "stealth.h"
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {
satori::Config g_config;
satori::EventBus *g_bus = nullptr;
const char kDataDir[] = "/data/user/0/com.tencent.mm";
char g_conf_path[512] = {};

void Status(cJSON *object, bool) {
    satori::SendStatus status{};
    satori::SendStatusGet(&status);
    cJSON *send = cJSON_CreateObject();
    if (send) {
        cJSON_AddItemToObject(object, "send", send);
        cJSON_AddBoolToObject(send, "ready", status.ready);
        cJSON_AddBoolToObject(send, "resolved", status.resolved);
        cJSON_AddBoolToObject(send, "dispatcher", status.dispatcher);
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
        cJSON_AddNumberToObject(send, "media", static_cast<double>(status.media));
        if (status.last_error[0]) cJSON_AddStringToObject(send, "last_error", status.last_error);
    }
    satori::LiveStats live{};
    satori::LiveStatsGet(&live);
    cJSON *events = cJSON_CreateObject();
    if (events) {
        cJSON_AddItemToObject(object, "events", events);
        cJSON_AddBoolToObject(events, "open", live.open);
        cJSON_AddBoolToObject(events, "watching", live.watching);
    }
    satori::KeepaliveStatus(object);
    satori::StealthStatus(object);
    cJSON_AddStringToObject(object, "dev", "hot-loaded build");
}

void *Serve(void *) {
    satori::StealthNameCurrentThread();
    const int listener = satori::Listen(g_config);
    if (listener < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriDev", "listen failed");
        return nullptr;
    }
    __android_log_print(ANDROID_LOG_INFO, "SatoriDev", "dev Satori listening at 127.0.0.1:%u", g_config.port);
    satori::Run(listener, g_config, g_bus, satori::WeChatBackend());
    return nullptr;
}

void *WatchAccount(void *) {
    satori::StealthNameCurrentThread();
    satori::Adapter *adapter = satori::CreateAdapter(kDataDir, g_bus);
    if (!adapter) return nullptr;
    for (;;) {
        satori::AdapterRefresh(adapter);
        const timespec delay{3, 0};
        nanosleep(&delay, nullptr);
    }
}

// Use only the authenticated Satori API, including in development.
void *Boot(void *) {
    satori::StealthNameCurrentThread();
    using GetVms = jint (*)(JavaVM **, jsize, jsize *);
    auto get_vms = reinterpret_cast<GetVms>(dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs"));
    if (!get_vms) {
        void *art = dlopen("libnativehelper.so", RTLD_NOW);
        if (art) get_vms = reinterpret_cast<GetVms>(dlsym(art, "JNI_GetCreatedJavaVMs"));
    }
    JavaVM *vm = nullptr;
    jsize count = 0;
    if (!get_vms || get_vms(&vm, 1, &count) != JNI_OK || !vm) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriDev", "no JavaVM");
        return nullptr;
    }
    const int fd = open(g_conf_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || !satori::ReadConfig(fd, &g_config)) {
        __android_log_print(ANDROID_LOG_ERROR, "SatoriDev", "bad dev conf %s", g_conf_path);
        if (fd >= 0) close(fd);
        return nullptr;
    }
    close(fd);
    satori::StealthInit(kDataDir);
    satori::SetTempDir("/data/user/0/com.tencent.mm/files/satori-wx-tmp-dev");
    satori::MediaSetSecret(g_config.token);
    satori::SetMediaResolver(satori::WeChatMediaResolver);
    satori::SetStatusProvider(Status);
    satori::SetPatProvider(satori::PatDispatch);
    satori::SendInit(vm);
    // The keeper under test, kept apart from the pinned module's (own notification id, channel,
    // wake-lock tag and state file): the instance number is the dev generation's port offset.
    satori::KeepaliveStart(vm, g_config, kDataDir, g_config.port - 5600);
    g_bus = satori::CreateBus();
    if (!g_bus) return nullptr;
    pthread_t thread;
    if (pthread_create(&thread, nullptr, Serve, nullptr) == 0) pthread_detach(thread);
    if (pthread_create(&thread, nullptr, WatchAccount, nullptr) == 0) pthread_detach(thread);
    satori::StartLiveStore(kDataDir, g_bus, 1);
    return nullptr;
}
} // namespace

// dlopen() holds the linker lock: only derive the config path and start a thread here.
__attribute__((constructor)) static void DevLoaded() {
    Dl_info info;
    if (!dladdr(reinterpret_cast<void *>(&DevLoaded), &info) || !info.dli_fname) return;
    snprintf(g_conf_path, sizeof(g_conf_path), "%s", info.dli_fname);
    char *dot = strrchr(g_conf_path, '.');
    if (!dot) return;
    strcpy(dot, ".conf");
    pthread_t thread;
    if (pthread_create(&thread, nullptr, Boot, nullptr) == 0) pthread_detach(thread);
}
