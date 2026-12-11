#include "stealth.h"

#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace satori {
namespace {

constexpr int kMaxMaps = 65536;
constexpr int kMaxFindings = 12;

// 只扫会出现在「模块/注入框架」名字里的词。宿主自己就有 zygisk/lsposed 之外的很多库，
// 所以清单越长噪声越大；这几项够把我们的痕迹和常见的注入痕迹挑出来。
constexpr const char *kTokens[] = {
    "satori", "zygisk", "magisk", "lsposed", "xposed", "riru", "shamiko", "frida", "/data/adb",
};

struct MapEntry {
    unsigned long long start;
    unsigned long long end;
    unsigned long long offset;
    char perms[5];
    char path[160];
};

struct SelfObject {
    bool found;
    unsigned long long base;
    const ElfW(Phdr) * phdr;
    size_t phnum;
};

struct SelfSeal {
    int segments;
    int sealed;
    unsigned long long sealed_bytes;
    int wx_left;
};

char g_data_dir[256];
SelfObject g_self;
SelfSeal g_seal;
bool g_ready;

bool ContainsToken(const char *text) {
    if (!text || !*text) return false;
    for (const char *token : kTokens) {
        const size_t n = strlen(token);
        for (const char *p = text; p && *p; ++p) {
            if (!strncasecmp(p, token, n)) return true;
        }
    }
    return false;
}

int ReadMaps(MapEntry *out, int cap) {
    FILE *file = fopen("/proc/self/maps", "re");
    if (!file) return -1;
    int count = 0;
    char line[512];
    while (count < cap && fgets(line, sizeof(line), file)) {
        unsigned long long start = 0, end = 0, offset = 0;
        char perms[5] = {};
        char path[160] = {};
        const int got = sscanf(line, "%llx-%llx %4s %llx %*s %*s %159[^\n]", &start, &end, perms, &offset, path);
        if (got < 4) continue;
        char *trimmed = path;
        while (*trimmed == ' ' || *trimmed == '\t') ++trimmed;
        if (trimmed != path) memmove(path, trimmed, strlen(trimmed) + 1);
        out[count].start = start;
        out[count].end = end;
        out[count].offset = offset;
        memcpy(out[count].perms, perms, 5);
        memcpy(out[count].path, path, sizeof(path));
        ++count;
    }
    fclose(file);
    return count;
}

int PermsToProt(const char *perms) {
    int prot = 0;
    if (perms[0] == 'r') prot |= PROT_READ;
    if (perms[1] == 'w') prot |= PROT_WRITE;
    if (perms[2] == 'x') prot |= PROT_EXEC;
    return prot;
}

// 找到自己的 ELF：取一个 .text 里的函数地址，看它落在哪个 dlpi_phdr 的 PT_LOAD 里。
int FindSelf(struct dl_phdr_info *info, size_t, void *data) {
    auto *self = static_cast<SelfObject *>(data);
    const unsigned long long addr = reinterpret_cast<unsigned long long>(&FindSelf);
    if (!info || info->dlpi_addr == 0) return 0;
    for (size_t i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        const unsigned long long start = info->dlpi_addr + ph->p_vaddr;
        const unsigned long long end = start + ph->p_memsz;
        if (addr < start || addr >= end) continue;
        self->found = true;
        self->base = info->dlpi_addr;
        self->phdr = info->dlpi_phdr;
        self->phnum = info->dlpi_phnum;
        return 1;
    }
    return 0;
}

// 只把「当前可写又可执行」的页降回 ELF 声明的权限，权限只减不增。Zygisk 的加载器把整段
// 数据映射成 RWX 时（[anon:.bss] 常见），这里会把 .bss 的 X 去掉；找不到自己就什么都不做。
SelfSeal SealSelf() {
    SelfSeal seal{};
    int capacity = 8192;
    int map_count = -1;
    MapEntry *maps = nullptr;
    while (capacity <= kMaxMaps) {
        MapEntry *grown = static_cast<MapEntry *>(realloc(maps, sizeof(MapEntry) * capacity));
        if (!grown) break;
        maps = grown;
        map_count = ReadMaps(maps, capacity);
        if (map_count < capacity) break;
        capacity *= 2;
    }
    if (!maps || map_count <= 0) {
        free(maps);
        return seal;
    }
    for (size_t i = 0; i < g_self.phnum; ++i) {
        const ElfW(Phdr) *ph = &g_self.phdr[i];
        if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
        ++seal.segments;
        const unsigned long long start = g_self.base + ph->p_vaddr;
        const unsigned long long end = start + ph->p_memsz;
        int desired = 0;
        if (ph->p_flags & PF_R) desired |= PROT_READ;
        if (ph->p_flags & PF_W) desired |= PROT_WRITE;
        if (ph->p_flags & PF_X) desired |= PROT_EXEC;
        for (int m = 0; m < map_count; ++m) {
            const MapEntry &map = maps[m];
            if (!strchr(map.perms, 'w') || !strchr(map.perms, 'x')) continue;
            const unsigned long long from = start > map.start ? start : map.start;
            const unsigned long long to = end < map.end ? end : map.end;
            if (to <= from) continue;
            const int prot = desired & PermsToProt(map.perms);
            if (prot == PermsToProt(map.perms)) continue;
            if (mprotect(reinterpret_cast<void *>(from), to - from, prot) == 0) {
                ++seal.sealed;
                seal.sealed_bytes += to - from;
            }
        }
    }
    // 收窄之后再数一遍自己还有多少 RWX。
    const int after = ReadMaps(maps, capacity);
    for (int m = 0; m < after; ++m) {
        const MapEntry &map = maps[m];
        if (!strchr(map.perms, 'w') || !strchr(map.perms, 'x')) continue;
        for (size_t i = 0; i < g_self.phnum; ++i) {
            const ElfW(Phdr) *ph = &g_self.phdr[i];
            if (ph->p_type != PT_LOAD || ph->p_memsz == 0) continue;
            const unsigned long long start = g_self.base + ph->p_vaddr;
            const unsigned long long end = start + ph->p_memsz;
            if (map.start < end && map.end > start) {
                ++seal.wx_left;
                break;
            }
        }
    }
    free(maps);
    return seal;
}

int ReadWhole(const char *path, char *out, size_t cap) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    size_t used = 0;
    while (used + 1 < cap) {
        const ssize_t n = read(fd, out + used, cap - 1 - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        if (n == 0) break;
        used += static_cast<size_t>(n);
    }
    out[used] = '\0';
    close(fd);
    return static_cast<int>(used);
}

char *ReadEnviron(size_t *size) {
    char *buffer = static_cast<char *>(malloc(65536));
    if (!buffer) return nullptr;
    const int n = ReadWhole("/proc/self/environ", buffer, 65536);
    if (n < 0) {
        free(buffer);
        return nullptr;
    }
    *size = static_cast<size_t>(n);
    return buffer;
}

// 注入框架可能把名字留在环境里；清掉之后宿主自己读 /proc/self/environ 也看不到。
int ScrubEnv() {
    size_t size = 0;
    char *buffer = ReadEnviron(&size);
    if (!buffer) return 0;
    int removed = 0;
    for (size_t at = 0; at < size;) {
        char *entry = buffer + at;
        const size_t len = strlen(entry);
        at += len + 1;
        char *eq = strchr(entry, '=');
        if (!eq) continue;
        if (!ContainsToken(entry)) continue;
        char name[128];
        const size_t name_len = static_cast<size_t>(eq - entry);
        if (name_len == 0 || name_len >= sizeof(name)) continue;
        memcpy(name, entry, name_len);
        name[name_len] = '\0';
        if (unsetenv(name) == 0) ++removed;
    }
    free(buffer);
    return removed;
}

int ReadTracerPid() {
    char status[8192];
    if (ReadWhole("/proc/self/status", status, sizeof(status)) < 0) return -1;
    const char *line = strstr(status, "\nTracerPid:");
    if (!line) line = strstr(status, "TracerPid:");
    if (!line) return -1;
    const char *colon = strchr(line, ':');
    return colon ? atoi(colon + 1) : -1;
}

void AddFinding(cJSON *array, int *count, const char *text) {
    if (!array || *count >= kMaxFindings) return;
    cJSON_AddItemToArray(array, cJSON_CreateString(text ? text : ""));
    ++*count;
}

void AddFindingf(cJSON *array, int *count, const char *fmt, ...) {
    if (!array || *count >= kMaxFindings) return;
    char line[240];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    AddFinding(array, count, line);
}

void AuditMaps(cJSON *out) {
    FILE *file = fopen("/proc/self/maps", "re");
    if (!file) {
        cJSON_AddNumberToObject(out, "entries", 0);
        cJSON_AddNumberToObject(out, "rwx", 0);
        cJSON_AddNumberToObject(out, "exec_anon", 0);
        cJSON_AddNumberToObject(out, "findings", 0);
        return;
    }
    int entries = 0;
    int rwx = 0;
    int exec_anon = 0;
    int findings = 0;
    cJSON *suspicious = cJSON_AddArrayToObject(out, "suspicious");
    char line[512];
    while (fgets(line, sizeof(line), file)) {
        unsigned long long start = 0, end = 0, offset = 0;
        char perms[5] = {};
        char path[160] = {};
        const int got = sscanf(line, "%llx-%llx %4s %llx %*s %*s %159[^\n]", &start, &end, perms, &offset, path);
        if (got < 4) continue;
        ++entries;
        char *trimmed = path;
        while (*trimmed == ' ' || *trimmed == '\t') ++trimmed;
        if (trimmed != path) memmove(path, trimmed, strlen(trimmed) + 1);
        const bool writable = strchr(perms, 'w') != nullptr;
        const bool executable = strchr(perms, 'x') != nullptr;
        if (writable && executable) ++rwx;
        if (executable && !path[0]) ++exec_anon;
        if (!ContainsToken(path)) continue;
        AddFindingf(suspicious, &findings, "%s %llx-%llx %s", perms, start, end, path);
    }
    fclose(file);
    cJSON_AddNumberToObject(out, "entries", entries);
    cJSON_AddNumberToObject(out, "rwx", rwx);
    cJSON_AddNumberToObject(out, "exec_anon", exec_anon);
    cJSON_AddNumberToObject(out, "findings", findings);
}

void AuditThreads(cJSON *out) {
    DIR *dir = opendir("/proc/self/task");
    if (!dir) return;
    int total = 0;
    int findings = 0;
    cJSON *suspicious = cJSON_AddArrayToObject(out, "suspicious");
    for (dirent *entry; (entry = readdir(dir));) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
        ++total;
        char path[320];
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
        char name[64] = {};
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        const ssize_t n = read(fd, name, sizeof(name) - 1);
        close(fd);
        if (n <= 0) continue;
        char *newline = strchr(name, '\n');
        if (newline) *newline = '\0';
        if (ContainsToken(name)) AddFindingf(suspicious, &findings, "tid %s %s", entry->d_name, name);
    }
    closedir(dir);
    cJSON_AddNumberToObject(out, "count", total);
    cJSON_AddNumberToObject(out, "findings", findings);
}

void AuditEnv(cJSON *out) {
    size_t size = 0;
    char *buffer = ReadEnviron(&size);
    int findings = 0;
    cJSON *suspicious = cJSON_AddArrayToObject(out, "suspicious");
    if (!buffer) {
        cJSON_AddNumberToObject(out, "findings", 0);
        return;
    }
    int total = 0;
    for (size_t at = 0; at < size;) {
        char *entry = buffer + at;
        const size_t len = strlen(entry);
        at += len + 1;
        ++total;
        const char *eq = strchr(entry, '=');
        const size_t name_len = eq ? static_cast<size_t>(eq - entry) : len;
        if (!ContainsToken(entry)) continue;
        char line[160];
        snprintf(line, sizeof(line), "%.*s", static_cast<int>(name_len > 100 ? 100 : name_len), entry);
        AddFinding(suspicious, &findings, line);
    }
    free(buffer);
    cJSON_AddNumberToObject(out, "count", total);
    cJSON_AddNumberToObject(out, "findings", findings);
}

void ScanDir(cJSON *suspicious, int *findings, const char *dir_path) {
    DIR *dir = opendir(dir_path);
    if (!dir) return;
    for (dirent *entry; (entry = readdir(dir));) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (!ContainsToken(entry->d_name)) continue;
        char line[240];
        snprintf(line, sizeof(line), "%s/%s", dir_path, entry->d_name);
        AddFinding(suspicious, findings, line);
    }
    closedir(dir);
}

void AuditFiles(cJSON *out) {
    cJSON *suspicious = cJSON_AddArrayToObject(out, "suspicious");
    int findings = 0;
    if (!g_data_dir[0]) {
        cJSON_AddNumberToObject(out, "findings", 0);
        cJSON_AddStringToObject(out, "store", "");
        return;
    }
    char files[400];
    snprintf(files, sizeof(files), "%s/files", g_data_dir);
    ScanDir(suspicious, &findings, files);
    char store[420];
    snprintf(store, sizeof(store), "%s/files/.svc", g_data_dir);
    ScanDir(suspicious, &findings, store);
    struct stat info{};
    char mode[8] = {};
    if (!stat(store, &info) && S_ISDIR(info.st_mode)) snprintf(mode, sizeof(mode), "%04o", info.st_mode & 0777);
    cJSON_AddStringToObject(out, "store", store);
    cJSON_AddStringToObject(out, "store_mode", mode);
    cJSON_AddNumberToObject(out, "findings", findings);
}

int FindingsOf(cJSON *object) {
    const cJSON *item = object ? cJSON_GetObjectItemCaseSensitive(object, "findings") : nullptr;
    return item && cJSON_IsNumber(item) ? item->valueint : 0;
}

// The audit walks /proc/self/maps, every thread, the environment and two directories. It is a
// diagnostic, not a control input: its answer changes only when the process gains a thread or a
// file. Caching it removes a ~20 ms stall from every status poll (the web UI polls this route).
pthread_mutex_t g_cache_mu = PTHREAD_MUTEX_INITIALIZER;
cJSON *g_cache = nullptr;
long long g_cache_at = 0;
unsigned long long g_cache_builds = 0;
constexpr long long kCacheTtlMs = 60 * 1000;

long long MonotonicMs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

cJSON *BuildStealth() {
    ++g_cache_builds;
    cJSON *stealth = cJSON_CreateObject();
    if (!stealth) return nullptr;
    cJSON_AddNumberToObject(stealth, "schema", 1);
    cJSON_AddBoolToObject(stealth, "initialized", g_ready);

    cJSON *maps = cJSON_AddObjectToObject(stealth, "maps");
    if (maps) AuditMaps(maps);
    cJSON *threads = cJSON_AddObjectToObject(stealth, "threads");
    if (threads) AuditThreads(threads);
    cJSON *env = cJSON_AddObjectToObject(stealth, "env");
    if (env) AuditEnv(env);
    cJSON *files = cJSON_AddObjectToObject(stealth, "files");
    if (files) AuditFiles(files);

    const int tracer = ReadTracerPid();
    cJSON_AddNumberToObject(stealth, "tracer_pid", tracer);
    cJSON_AddBoolToObject(stealth, "traced", tracer > 0);

    cJSON *self = cJSON_AddObjectToObject(stealth, "self");
    if (self) {
        cJSON_AddBoolToObject(self, "found", g_self.found);
        if (g_self.found) {
            char base[32];
            snprintf(base, sizeof(base), "%llx", g_self.base);
            cJSON_AddStringToObject(self, "base", base);
        }
        cJSON_AddNumberToObject(self, "segments", g_seal.segments);
        cJSON_AddNumberToObject(self, "sealed", g_seal.sealed);
        cJSON_AddNumberToObject(self, "sealed_bytes", static_cast<double>(g_seal.sealed_bytes));
        cJSON_AddNumberToObject(self, "wx_left", g_seal.wx_left);
    }

    const bool clean =
        FindingsOf(maps) == 0 && FindingsOf(threads) == 0 && FindingsOf(env) == 0 && FindingsOf(files) == 0;
    cJSON_AddBoolToObject(stealth, "clean", clean);
    return stealth;
}

void ReplaceCache(cJSON *fresh) {
    if (!fresh) return;
    cJSON_Delete(g_cache);
    g_cache = fresh;
    g_cache_at = MonotonicMs();
}
} // namespace

static const char *StealthThreadName() {
    static const char *const kNames[] = {
        "pool-4-thread-1", "pool-5-thread-2", "pool-6-thread-3",
        "pool-7-thread-4", "pool-8-thread-5", "pool-9-thread-6",
    };
    static unsigned next;
    const unsigned index = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % (sizeof(kNames) / sizeof(kNames[0]));
    return kNames[index];
}

void StealthNameCurrentThread() { pthread_setname_np(pthread_self(), StealthThreadName()); }

void StealthInit(const char *data_dir) {
    if (data_dir && *data_dir && !g_data_dir[0]) {
        snprintf(g_data_dir, sizeof(g_data_dir), "%s", data_dir);
    }
    ScrubEnv();
    g_self = SelfObject{};
    dl_iterate_phdr(FindSelf, &g_self);
    g_seal = g_self.found ? SealSelf() : SelfSeal{};
    g_ready = true;
    // Build once on the startup thread: the first status request then never pays the audit.
    cJSON *fresh = BuildStealth();
    pthread_mutex_lock(&g_cache_mu);
    ReplaceCache(fresh);
    pthread_mutex_unlock(&g_cache_mu);
}

void StealthStatus(cJSON *object) {
    if (!object) return;
    cJSON *copy = nullptr;
    const long long now = MonotonicMs();
    pthread_mutex_lock(&g_cache_mu);
    if (!g_cache || now - g_cache_at >= kCacheTtlMs) ReplaceCache(BuildStealth());
    if (g_cache) copy = cJSON_Duplicate(g_cache, true);
    const long long age = g_cache_at ? now - g_cache_at : -1;
    const unsigned long long builds = g_cache_builds;
    pthread_mutex_unlock(&g_cache_mu);
    if (copy) {
        cJSON_AddNumberToObject(copy, "cache_age_ms", static_cast<double>(age));
        cJSON_AddNumberToObject(copy, "cache_builds", static_cast<double>(builds));
        cJSON_AddItemToObject(object, "stealth", copy);
    }
}

} // namespace satori
