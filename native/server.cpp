#include "server.h"
#include "media.h"
#include "wx_paths.h"
#include "protocol.h"
#include "multipart.h"
#include "stealth.h"
#include "tempstore.h"
#include "upload_stream.h"
#include "version.h"
#include "webhook.h"
#include "ws_crypto.h"
#include "vendor/cjson/cJSON.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

// Every error body keeps the legacy `code`/`message` pair and carries the versioned contract
// classification. Backend-specific diagnostics stay behind a searchable reference.
#define ERROR_BODY(slug, text)                                                                                         \
    "{\"contract\":\"satori-link/v1\",\"code\":\"" slug "\",\"message\":\"" text                                       \
    "\",\"category\":\"platform_error\",\"retry_class\":\"never\",\"diagnostic_ref\":\"diag://satori-wx\"}"
#define ERROR_UNSUPPORTED_BODY(slug, text)                                                                             \
    "{\"contract\":\"satori-link/v1\",\"code\":\"" slug "\",\"message\":\"" text                                       \
    "\",\"category\":\"unsupported\",\"retry_class\":\"never\"}"
#define ERROR_INVALID_TARGET_BODY(slug, text)                                                                          \
    "{\"contract\":\"satori-link/v1\",\"code\":\"" slug "\",\"message\":\"" text                                       \
    "\",\"category\":\"invalid_target\",\"retry_class\":\"never\"}"
#define ERROR_TEMP_BODY(slug, text)                                                                                    \
    "{\"contract\":\"satori-link/v1\",\"code\":\"" slug "\",\"message\":\"" text                                       \
    "\",\"category\":\"temporarily_unavailable\",\"retry_class\":\"safe\"}"
#define ERROR_PERMISSION_BODY(slug, text)                                                                              \
    "{\"contract\":\"satori-link/v1\",\"code\":\"" slug "\",\"message\":\"" text                                       \
    "\",\"category\":\"permission_denied\",\"retry_class\":\"never\"}"

namespace satori {
namespace {
// A stop pipe lets the module close the listener from another thread when the master switch is
// turned off: poll() wakes on it, the loop drops every client and closes the port.
int g_stop_read = -1, g_stop_write = -1;
bool g_stop_requested = false; // protected by g_stop_mu
pthread_mutex_t g_stop_mu = PTHREAD_MUTEX_INITIALIZER;
constexpr size_t kHeader = 8192, kMessage = 16384, kInput = kHeader + kMessage;
// Only `upload.create` may carry a larger body, and only from an authenticated caller: the
// token is checked from the headers alone, before a single body byte is buffered.
constexpr size_t kUploadMax = 16u << 20;
// `upload.create` is the exception to the exception: a multipart body bigger than one JSON
// message is never buffered. It is parsed as it arrives and written straight to the temp store,
// so only the disk bounds it (a video is tens to hundreds of MiB). Same rule: the token is
// checked from the headers before the first body byte is read.
constexpr uint64_t kUploadStreamMax = 1ull << 30;
// A client that lets this much data back up unread is a stalled consumer, not a busy one.
constexpr size_t kOutputMax = 4u << 20;
// Stop replaying history into a connection while this much is still waiting to be written.
constexpr size_t kOutputSoft = 256u << 10;
constexpr size_t kChunk = 64u << 10;
constexpr int kClients = 32;
constexpr int64_t kRequestMs = 10000, kHeartbeatMs = 20000, kHeartbeatTimeoutMs = 45000, kStreamMs = 20000;
// Registered by the module; null in tests and standalone tools.
StatusProvider g_status_provider = nullptr;
PatProvider g_pat_provider = nullptr;
MediaResolver g_media_resolver = nullptr;
WebHooks *g_hooks = nullptr;
const Backend *g_backend = nullptr;
bool g_has_token = false;
uint64_t g_started_epoch_ms = 0;
uint64_t g_ws_pings = 0, g_ws_pongs = 0, g_ws_reaped = 0, g_last_pong_ms = 0;
cJSON *BuildCapabilityObject(Hub *hub);
uint64_t WallMs() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1000000;
}
// Buffers are heap-allocated per connection and freed on Drop: eight fixed 60 KiB structs sat
// resident for the life of WeChat, and none of them could hold a real upload or a real image.
struct Client {
    int fd;
    int slot;
    bool ws, identified, closing, fragmented, continued;
    // Set while a deferred RPC owns this response: the event loop must not parse another HTTP
    // request on this connection, and a completion is accepted only for this exact job.
    uint64_t async_id;
    int64_t deadline, next_ping;
    uint64_t cursor, replay_until;
    size_t used, pending, sent, fragments;
    size_t input_capacity, output_capacity;
    char *input, *output, *message;
    // A response body streamed from a file (proxy media): read a chunk whenever the socket
    // has drained, so a multi-megabyte video never has to fit in memory.
    int file_fd;
    uint64_t file_left;
    // A multipart upload being written to the temp store as it arrives (see kUploadStreamMax).
    struct UploadJob *upload;
};
struct UploadJob {
    UploadStream *stream;
    char platform[64], user[160];
};
void UploadFree(UploadJob *job) {
    if (!job) return;
    UploadEnd(job->stream);
    free(job);
}

// ---- deferred RPCs -------------------------------------------------------------------------
// A message.create can spend up to 12 seconds inside WeChat waiting for a picture/video row.
// Running it on the poll thread froze every WebSocket event and every status/health request for
// that long (measured: 1.08 s for a 5 KiB video). The event loop now owns only parsing, sockets
// and the hub; one serial worker performs the WeChat call and posts the serialized response back
// through an eventfd. Serial is deliberate: WeChat's send pipeline is not re-entrant across
// arbitrary callers, and one-at-a-time preserves the order a client submitted.
constexpr int kRpcJobs = 16;
constexpr int kRpcDone = 32;
constexpr int64_t kDeferredMs = 60000;
struct RpcJob {
    uint64_t id;
    int slot;
    const Backend *backend;
    const Method *method;
    cJSON *body;
    char platform[64];
    char user[160];
    bool contract_mode;
    char idem_header[384];
    char session_id[48];
    uint32_t session_epoch;
    uint64_t sequence;
};
struct RpcDone {
    uint64_t id;
    int slot;
    int status;
    char *body;
};
pthread_mutex_t g_rpc_mu = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_rpc_cond = PTHREAD_COND_INITIALIZER;
RpcJob g_rpc_jobs[kRpcJobs];
int g_rpc_head = 0, g_rpc_count = 0;
RpcDone g_rpc_done[kRpcDone];
int g_rpc_done_head = 0, g_rpc_done_count = 0;
uint64_t g_rpc_next = 1;
int g_rpc_fd = -1;
bool g_rpc_started = false, g_rpc_stopping = false;

void RpcWorker();
bool RpcPoolStart() {
    if (g_rpc_started) return true;
    g_rpc_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g_rpc_fd < 0) return false;
    pthread_t thread;
    if (pthread_create(
            &thread, nullptr,
            [](void *) -> void * {
                RpcWorker();
                return nullptr;
            },
            nullptr)) {
        close(g_rpc_fd);
        g_rpc_fd = -1;
        return false;
    }
    pthread_detach(thread);
    g_rpc_started = true;
    return true;
}
void RpcWake() {
    if (g_rpc_fd < 0) return;
    const uint64_t one = 1;
    while (write(g_rpc_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
}
void RpcWorker() {
    StealthNameCurrentThread();
    for (;;) {
        pthread_mutex_lock(&g_rpc_mu);
        while (!g_rpc_count && !g_rpc_stopping) pthread_cond_wait(&g_rpc_cond, &g_rpc_mu);
        if (!g_rpc_count && g_rpc_stopping) {
            pthread_mutex_unlock(&g_rpc_mu);
            return;
        }
        RpcJob job = g_rpc_jobs[g_rpc_head];
        g_rpc_head = (g_rpc_head + 1) % kRpcJobs;
        --g_rpc_count;
        pthread_mutex_unlock(&g_rpc_mu);

        Request request{};
        request.method = job.method;
        request.platform = job.platform;
        request.user = job.user;
        request.params = job.body;
        request.contract_mode = job.contract_mode;
        request.idempotency_key = job.idem_header[0] ? job.idem_header : nullptr;
        request.session_id = job.session_id[0] ? job.session_id : "unknown";
        request.session_epoch = job.session_epoch ? job.session_epoch : 1;
        request.sequence = job.sequence;
        Response response = job.backend->call(job.backend->context, request);
        int status = response.status >= 200 && response.status <= 599 ? response.status : 500;
        char *body = response.body ? cJSON_PrintUnformatted(response.body) : nullptr;
        cJSON_Delete(response.body);
        cJSON_Delete(job.body);
        if (!body) body = strdup("{}");
        if (!body) status = 500;

        pthread_mutex_lock(&g_rpc_mu);
        if (g_rpc_done_count == kRpcDone) {
            // No loop is draining (server stopped). Drop this response; the socket is gone too.
            free(body);
        } else {
            RpcDone &done = g_rpc_done[(g_rpc_done_head + g_rpc_done_count) % kRpcDone];
            done.id = job.id;
            done.slot = job.slot;
            done.status = status;
            done.body = body;
            ++g_rpc_done_count;
            RpcWake();
        }
        pthread_mutex_unlock(&g_rpc_mu);
    }
}
bool RpcSubmit(const Client &c, const Backend *backend, const Method *method, cJSON *body, const char *platform,
               const char *user, bool contract_mode, const char *idem_header, const char *session_id,
               uint32_t session_epoch, uint64_t sequence, uint64_t *id) {
    pthread_mutex_lock(&g_rpc_mu);
    const bool started = g_rpc_started || RpcPoolStart();
    if (!started || g_rpc_count == kRpcJobs) {
        pthread_mutex_unlock(&g_rpc_mu);
        return false;
    }
    RpcJob &job = g_rpc_jobs[(g_rpc_head + g_rpc_count) % kRpcJobs];
    job = RpcJob{};
    job.id = g_rpc_next++;
    job.slot = c.slot;
    job.backend = backend;
    job.method = method;
    job.body = body;
    snprintf(job.platform, sizeof(job.platform), "%s", platform ? platform : "");
    snprintf(job.user, sizeof(job.user), "%s", user ? user : "");
    job.contract_mode = contract_mode;
    snprintf(job.idem_header, sizeof(job.idem_header), "%s", idem_header ? idem_header : "");
    snprintf(job.session_id, sizeof(job.session_id), "%s", session_id ? session_id : "");
    job.session_epoch = session_epoch;
    job.sequence = sequence;
    ++g_rpc_count;
    *id = job.id;
    pthread_cond_signal(&g_rpc_cond);
    pthread_mutex_unlock(&g_rpc_mu);
    return true;
}
void RpcDrain(int fd) {
    if (fd < 0) return;
    uint64_t value;
    while (read(fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
}
void RpcDiscard() {
    pthread_mutex_lock(&g_rpc_mu);
    while (g_rpc_done_count) {
        free(g_rpc_done[g_rpc_done_head].body);
        g_rpc_done_head = (g_rpc_done_head + 1) % kRpcDone;
        --g_rpc_done_count;
    }
    pthread_mutex_unlock(&g_rpc_mu);
}
void RpcCancelQueued() {
    pthread_mutex_lock(&g_rpc_mu);
    while (g_rpc_count) {
        cJSON_Delete(g_rpc_jobs[g_rpc_head].body);
        g_rpc_jobs[g_rpc_head].body = nullptr;
        g_rpc_head = (g_rpc_head + 1) % kRpcJobs;
        --g_rpc_count;
    }
    pthread_mutex_unlock(&g_rpc_mu);
}
int64_t Now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}
bool TokenValid(const char *token) {
    const size_t size = strlen(token);
    if (size < 32 || size > 128) return false;
    for (size_t i = 0; i < size; ++i) {
        const unsigned char c = token[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return false;
    }
    return true;
}
bool EqualToken(const char *a, const char *b) {
    const size_t size = strlen(a);
    if (size != strlen(b)) return false;
    unsigned diff = 0;
    for (size_t i = 0; i < size; ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}
void Drop(Client &c) {
    if (c.fd >= 0) {
        close(c.fd);
        // Only WebSocket clients count: transient HTTP requests would make the keeper toggle
        // the Wi-Fi lock on every status poll. c.ws stays set, so this cannot double-count.
        if (c.ws && g_client_count > 0) {
            g_client_count = g_client_count - 1;
            NotifyStateChanged();
        }
    }
    if (c.file_fd >= 0) close(c.file_fd);
    UploadFree(c.upload);
    c.upload = nullptr;
    free(c.input);
    free(c.output);
    free(c.message);
    c.fd = -1;
    c.slot = -1;
    c.async_id = 0;
    c.file_fd = -1;
    c.file_left = 0;
    c.input = c.output = c.message = nullptr;
    c.input_capacity = c.output_capacity = c.used = c.pending = c.sent = c.fragments = 0;
}
// Makes room for `extra` more output bytes (compacting first). False when the connection is
// gone or the backlog would pass kOutputMax.
bool Reserve(Client &c, size_t extra) {
    if (c.fd < 0) return false;
    if (c.sent) {
        memmove(c.output, c.output + c.sent, c.pending - c.sent);
        c.pending -= c.sent;
        c.sent = 0;
    }
    if (extra > kOutputMax - c.pending) return false;
    const size_t need = c.pending + extra;
    if (need > c.output_capacity) {
        size_t capacity = c.output_capacity ? c.output_capacity : 4096;
        while (capacity < need) capacity *= 2;
        if (capacity > kOutputMax) capacity = kOutputMax;
        char *grown = static_cast<char *>(realloc(c.output, capacity));
        if (!grown) return false;
        c.output = grown;
        c.output_capacity = capacity;
    }
    return true;
}
bool Queue(Client &c, const void *data, size_t size) {
    if (!Reserve(c, size)) {
        Drop(c);
        return false;
    }
    memcpy(c.output + c.pending, data, size);
    c.pending += size;
    return true;
}
void Reply(Client &c, int code, const char *reason, const char *body, const char *allow = "POST") {
    char header[384];
    char allowed[48] = {};
    if (code == 405) snprintf(allowed, sizeof(allowed), "Allow: %s\r\n", allow);
    const int size = snprintf(header, sizeof(header),
                              "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                              "Content-Length: %zu\r\nConnection: close\r\nCache-Control: no-store\r\n%s\r\n",
                              code, reason, strlen(body), allowed);
    if (Queue(c, header, size)) Queue(c, body, strlen(body));
    c.closing = true;
}
// Delivers deferred results. Runs on the poll thread, so a completion is only applied to the
// exact connection and job that asked for it; a client that timed out or disconnected leaves
// its result to be freed here.
void RpcCompletions(Client *clients) {
    for (;;) {
        RpcDone done{};
        pthread_mutex_lock(&g_rpc_mu);
        if (!g_rpc_done_count) {
            pthread_mutex_unlock(&g_rpc_mu);
            break;
        }
        done = g_rpc_done[g_rpc_done_head];
        g_rpc_done_head = (g_rpc_done_head + 1) % kRpcDone;
        --g_rpc_done_count;
        pthread_mutex_unlock(&g_rpc_mu);
        Client *c = done.slot >= 0 && done.slot < kClients ? &clients[done.slot] : nullptr;
        if (c && c->fd >= 0 && c->async_id == done.id && !c->closing) {
            c->async_id = 0;
            const int code = done.status >= 200 && done.status <= 599 ? done.status : 500;
            const char *reason = code < 300    ? "OK"
                                 : code == 404 ? "Not Found"
                                 : code == 501 ? "Not Implemented"
                                               : "Request Failed";
            Reply(*c, code, reason, done.body ? done.body : "{}");
        }
        free(done.body);
    }
}
void Frame(Client &c, unsigned opcode, const void *payload, size_t size) {
    unsigned char header[10] = {static_cast<unsigned char>(0x80 | opcode), static_cast<unsigned char>(size)};
    size_t n = 2;
    if (size >= 65536) {
        header[1] = 127;
        for (int i = 0; i < 8; ++i)
            header[2 + i] = static_cast<unsigned char>(static_cast<uint64_t>(size) >> (56 - 8 * i));
        n = 10;
    } else if (size >= 126) {
        header[1] = 126;
        header[2] = size >> 8;
        header[3] = size & 255;
        n = 4;
    }
    if (Queue(c, header, n)) Queue(c, payload, size);
}
void Close(Client &c, unsigned code) {
    const unsigned char payload[] = {static_cast<unsigned char>(code >> 8), static_cast<unsigned char>(code)};
    Frame(c, 8, payload, sizeof(payload));
    c.closing = true;
    c.deadline = Now() + 1000;
}
void Raw(Client &c, int code, const char *reason, const char *content_type, const void *data, size_t size, bool cors) {
    char header[384];
    const int n = snprintf(header, sizeof(header),
                           "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                           "Connection: close\r\nCache-Control: no-store\r\n%s\r\n",
                           code, reason, content_type, size, cors ? "Access-Control-Allow-Origin: *\r\n" : "");
    if (Queue(c, header, n)) Queue(c, data, size);
    c.closing = true;
}
void RawJson(Client &c, int code, const char *reason, const char *body) {
    Raw(c, code, reason, "application/json", body, strlen(body), true);
}
// Reads the next chunk of a streamed body into the (drained) output buffer.
bool FillFromFile(Client &c) {
    const size_t want = c.file_left < kChunk ? static_cast<size_t>(c.file_left) : kChunk;
    if (!Reserve(c, want)) return false;
    ssize_t n;
    do {
        n = read(c.file_fd, c.output + c.pending, want);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) return false; // The file shrank under us: better to cut the connection than lie.
    c.pending += static_cast<size_t>(n);
    c.file_left -= static_cast<uint64_t>(n);
    if (!c.file_left) {
        close(c.file_fd);
        c.file_fd = -1;
    }
    return true;
}
// Parses a single `bytes=a-b` / `bytes=a-` / `bytes=-n` range against `size`. Returns 0 when
// there is no (usable) Range header, 1 for a satisfiable range, -1 when it lies outside the
// file. Multiple ranges are ignored: the whole file is a valid answer to any of them.
int ParseRange(const char *header, uint64_t size, uint64_t *first, uint64_t *last) {
    if (!header || strncasecmp(header, "bytes=", 6)) return 0;
    const char *p = header + 6;
    if (strchr(p, ',')) return 0;
    auto number = [&](uint64_t *out) {
        if (*p < '0' || *p > '9') return false;
        uint64_t value = 0;
        while (*p >= '0' && *p <= '9') {
            if (value > (UINT64_MAX - 9) / 10) return false;
            value = value * 10 + static_cast<uint64_t>(*p++ - '0');
        }
        *out = value;
        return true;
    };
    uint64_t a = 0, b = 0;
    if (*p == '-') {
        ++p;
        if (!number(&b) || *p || b == 0) return 0;
        if (size == 0) return -1;
        *first = b >= size ? 0 : size - b;
        *last = size - 1;
        return 1;
    }
    if (!number(&a) || *p++ != '-') return 0;
    if (*p) {
        if (!number(&b) || *p || b < a) return 0;
    } else
        b = size ? size - 1 : 0;
    if (a >= size) return -1;
    *first = a;
    *last = b >= size ? size - 1 : b;
    return 1;
}
struct MediaHeaders {
    const char *owner_login = "";
    const char *filename = "";
    const char *sha256 = "";
    uint64_t expires_at_ms = 0;
    uint64_t ttl_ms = 0;
    uint64_t max_bytes = 0;
    bool range = true;
    bool streaming = true;
};
struct ShaCacheEntry {
    char path[1200];
    int64_t mtime;
    uint64_t size;
    char sha[65];
};
pthread_mutex_t g_sha_mu = PTHREAD_MUTEX_INITIALIZER;
ShaCacheEntry g_sha_cache[128];
int g_sha_next = 0;
const char *CachedFileSha(const char *path, const struct stat &info) {
    pthread_mutex_lock(&g_sha_mu);
    for (const auto &entry : g_sha_cache) {
        if (entry.sha[0] && !strcmp(entry.path, path) && entry.size == static_cast<uint64_t>(info.st_size) &&
            entry.mtime == static_cast<int64_t>(info.st_mtime)) {
            static thread_local char out[65];
            memcpy(out, entry.sha, 65);
            pthread_mutex_unlock(&g_sha_mu);
            return out;
        }
    }
    pthread_mutex_unlock(&g_sha_mu);
    char sha[65] = {};
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        Sha256Ctx ctx;
        Sha256Init(&ctx);
        char buf[64 * 1024];
        for (;;) {
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n <= 0) break;
            Sha256Update(&ctx, buf, static_cast<size_t>(n));
        }
        close(fd);
        unsigned char digest[32];
        Sha256Final(&ctx, digest);
        static const char hex[] = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) {
            sha[i * 2] = hex[digest[i] >> 4];
            sha[i * 2 + 1] = hex[digest[i] & 15];
        }
        sha[64] = 0;
    }
    pthread_mutex_lock(&g_sha_mu);
    auto &slot = g_sha_cache[g_sha_next];
    g_sha_next = (g_sha_next + 1) % 128;
    snprintf(slot.path, sizeof(slot.path), "%s", path);
    slot.mtime = static_cast<int64_t>(info.st_mtime);
    slot.size = static_cast<uint64_t>(info.st_size);
    memcpy(slot.sha, sha, sizeof(slot.sha));
    static thread_local char out[65];
    memcpy(out, sha, 65);
    pthread_mutex_unlock(&g_sha_mu);
    return out;
}
// Answers with the header now and streams the body from `fd` as the socket drains. Takes
// ownership of `fd`. `range` is the raw Range header value (or empty).
void StreamFile(Client &c, int fd, const char *content_type, const char *range, bool head,
                const MediaHeaders &meta = MediaHeaders{}) {
    struct stat info{};
    if (fstat(fd, &info) || !S_ISREG(info.st_mode)) {
        close(fd);
        RawJson(c, 404, "Not Found", ERROR_INVALID_TARGET_BODY("not_found", "not found"));
        return;
    }
    const uint64_t size = static_cast<uint64_t>(info.st_size);
    uint64_t first = 0, last = size ? size - 1 : 0;
    const int ranged = ParseRange(range, size, &first, &last);
    if (ranged < 0) {
        close(fd);
        static const char body[] = ERROR_INVALID_TARGET_BODY("range_not_satisfiable", "range not satisfiable");
        char header[512];
        const int n = snprintf(header, sizeof(header),
                               "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Type: application/json\r\n"
                               "Content-Range: bytes */%llu\r\nContent-Length: %zu\r\nConnection: close\r\n"
                               "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
                               static_cast<unsigned long long>(size), sizeof(body) - 1);
        if (Queue(c, header, static_cast<size_t>(n))) Queue(c, body, sizeof(body) - 1);
        c.closing = true;
        return;
    }
    const uint64_t length = size ? last - first + 1 : 0;
    TempStoreNoteServed(length);
    char header[2048];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\n"
                     "Accept-Ranges: %s\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n"
                     "Cache-Control: private, max-age=60\r\nAccess-Control-Allow-Origin: *\r\n",
                     ranged ? "206 Partial Content" : "200 OK", content_type, static_cast<unsigned long long>(length),
                     meta.range ? "bytes" : "none");
    if (ranged && meta.range)
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "Content-Range: bytes %llu-%llu/%llu\r\n",
                      static_cast<unsigned long long>(first), static_cast<unsigned long long>(last),
                      static_cast<unsigned long long>(size));
    if (meta.owner_login && *meta.owner_login)
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "X-Media-Owner: %s\r\n", meta.owner_login);
    if (meta.sha256 && *meta.sha256) {
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "X-Media-Sha256: %s\r\nETag: \"%s\"\r\n",
                      meta.sha256, meta.sha256);
    }
    if (meta.filename && *meta.filename) {
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n),
                      "Content-Disposition: inline; filename*=UTF-8''");
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(meta.filename);
             *p && static_cast<size_t>(n) + 4 < sizeof(header); ++p) {
            if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' ||
                *p == '_' || *p == '-') {
                header[n++] = static_cast<char>(*p);
            } else {
                n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "%%%02X", *p);
            }
        }
        if (static_cast<size_t>(n) + 2 < sizeof(header)) {
            header[n++] = '\r';
            header[n++] = '\n';
        }
    }
    if (meta.expires_at_ms)
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "X-Media-Expires-At-Ms: %llu\r\n",
                      static_cast<unsigned long long>(meta.expires_at_ms));
    if (meta.ttl_ms)
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "X-Media-Ttl-Ms: %llu\r\n",
                      static_cast<unsigned long long>(meta.ttl_ms));
    if (meta.max_bytes)
        n += snprintf(header + n, sizeof(header) - static_cast<size_t>(n), "X-Media-Max-Bytes: %llu\r\n",
                      static_cast<unsigned long long>(meta.max_bytes));
    if (static_cast<size_t>(n) + 2 < sizeof(header)) {
        header[n++] = '\r';
        header[n++] = '\n';
        header[n] = 0;
    } else {
        n = -1;
    }
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(header) || !Queue(c, header, static_cast<size_t>(n))) {
        close(fd);
        return;
    }
    c.closing = true;
    if (head || !length || (first && lseek(fd, static_cast<off_t>(first), SEEK_SET) < 0)) {
        close(fd);
        return;
    }
    c.file_fd = fd;
    c.file_left = length;
    c.deadline = Now() + kStreamMs;
}
// Decodes %XX in place; false on a malformed escape or an embedded NUL.
bool PercentDecode(const char *in, char *out, size_t capacity) {
    size_t used = 0;
    for (; *in; ++in) {
        unsigned char ch = static_cast<unsigned char>(*in);
        if (ch == '%') {
            auto hex = [](char h) {
                return h >= '0' && h <= '9'   ? h - '0'
                       : h >= 'a' && h <= 'f' ? h - 'a' + 10
                       : h >= 'A' && h <= 'F' ? h - 'A' + 10
                                              : -1;
            };
            const int high = in[1] ? hex(in[1]) : -1, low = high >= 0 && in[2] ? hex(in[2]) : -1;
            if (high < 0 || low < 0) return false;
            ch = static_cast<unsigned char>(high * 16 + low);
            in += 2;
            if (!ch) return false;
        }
        if (used + 1 >= capacity) return false;
        out[used++] = static_cast<char>(ch);
    }
    out[used] = 0;
    return true;
}
// `/v1/proxy/{url}` per Satori's resource route: external links must match an advertised
// proxy_urls prefix (none here, so they are 403), while `internal:{platform}/{user}/{path}`
// links are served by the owning login. Two internal routes exist: `_tmp` (the target of the
// built-in upload.create) and whatever the registered media resolver accepts (received
// message media, signed by this process). This route deliberately needs no Authorization
// header so a plain <img src> can use it. Clients differ on whether they percent-encode the
// link, so it is decoded first.
void Proxy(Client &c, Hub *hub, const char *raw_url, const char *range, bool head) {
    char url_buf[2048];
    if (!PercentDecode(raw_url, url_buf, sizeof(url_buf))) {
        RawJson(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_url", "invalid url"));
        return;
    }
    const char *url = url_buf;
    if (!strncmp(url, "internal:", 9)) {
        const char *platform = url + 9, *slash = strchr(platform, '/');
        if (!slash || slash == platform) {
            RawJson(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_internal_url", "invalid internal url"));
            return;
        }
        const char *user = slash + 1, *slash2 = strchr(user, '/');
        if (!slash2 || slash2 == user || !slash2[1]) {
            RawJson(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_internal_url", "invalid internal url"));
            return;
        }
        char platform_buf[64], user_buf[160];
        const size_t platform_size = slash - platform, user_size = slash2 - user;
        if (platform_size >= sizeof(platform_buf) || user_size >= sizeof(user_buf)) {
            RawJson(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_internal_url", "invalid internal url"));
            return;
        }
        memcpy(platform_buf, platform, platform_size);
        platform_buf[platform_size] = 0;
        memcpy(user_buf, user, user_size);
        user_buf[user_size] = 0;
        if (!FindLogin(hub, platform_buf, user_buf)) {
            RawJson(c, 404, "Not Found", ERROR_INVALID_TARGET_BODY("login_not_found", "login not found"));
            return;
        }
        const char *path = slash2 + 1;
        if (!strncmp(path, "_tmp/", 5)) {
            const TempFile *file = TempStoreGet(path + 5);
            if (!file) {
                if (TempStoreRecentlyExpired(path + 5))
                    RawJson(c, 404, "Not Found", ERROR_INVALID_TARGET_BODY("media_expired", "media expired"));
                else
                    RawJson(c, 404, "Not Found", ERROR_INVALID_TARGET_BODY("media_not_found", "media not found"));
                return;
            }
            const int fd = open(file->path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) {
                RawJson(c, 404, "Not Found",
                        ERROR_INVALID_TARGET_BODY("media_not_found", "media not found or expired"));
                return;
            }
            char owner_login[256];
            snprintf(owner_login, sizeof(owner_login), "%s:%s", platform_buf, user_buf);
            MediaHeaders meta;
            meta.owner_login = owner_login;
            meta.filename = file->original;
            meta.sha256 = file->sha256;
            meta.expires_at_ms = file->expires_at_ms;
            meta.ttl_ms = file->ttl_ms;
            meta.max_bytes = 1ull << 30;
            StreamFile(c, fd, file->content_type, range, head, meta);
            return;
        }
        MediaFile media;
        if (g_media_resolver && g_media_resolver(user_buf, path, &media)) {
            const int fd = open(media.path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) {
                RawJson(c, 404, "Not Found", ERROR_INVALID_TARGET_BODY("media_not_found", "media not found"));
                return;
            }
            struct stat st{};
            char owner_login[256], filename[300], sha[65] = {};
            snprintf(owner_login, sizeof(owner_login), "%s:%s", platform_buf, user_buf);
            const char *base = strrchr(media.path, '/');
            snprintf(filename, sizeof(filename), "%s", base ? base + 1 : media.path);
            if (!fstat(fd, &st)) {
                const char *cached = CachedFileSha(media.path, st);
                if (cached && *cached) snprintf(sha, sizeof(sha), "%s", cached);
            }
            MediaHeaders meta;
            meta.owner_login = owner_login;
            meta.filename = filename;
            meta.sha256 = sha;
            meta.max_bytes = 1ull << 30;
            meta.ttl_ms = 604800000ull;
            meta.expires_at_ms = WallMs() + meta.ttl_ms;
            StreamFile(c, fd, media.content_type, range, head, meta);
            return;
        }
        RawJson(c, 404, "Not Found", ERROR_UNSUPPORTED_BODY("unknown_internal_route", "unknown internal route"));
        return;
    }
    const bool http = !strncmp(url, "http://", 7) || !strncmp(url, "https://", 8);
    const char *host = url + (http ? (url[4] == 's' ? 8 : 7) : 0);
    if (!http || !*host || *host == '/' || *host == '?' || *host == '#') {
        RawJson(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_url", "invalid url"));
        return;
    }
    const cJSON *urls = cJSON_GetObjectItemCaseSensitive(Meta(hub), "proxy_urls");
    for (const cJSON *p = urls ? urls->child : nullptr; p; p = p->next)
        if (cJSON_IsString(p) && *p->valuestring && !strncmp(url, p->valuestring, strlen(p->valuestring))) {
            // Advertised prefixes are never registered: this build has no outbound HTTP client.
            RawJson(c, 501, "Not Implemented",
                    ERROR_UNSUPPORTED_BODY("proxy_not_implemented", "proxying external urls is not implemented"));
            return;
        }
    RawJson(c, 403, "Forbidden", ERROR_PERMISSION_BODY("forbidden", "proxy url not allowed"));
}
// A platform or user id that is safe to put in an internal: link and a file name.
bool ValidLoginPart(const char *id, size_t capacity = 128) {
    const size_t size = strlen(id);
    if (!size || size >= 128 || size >= capacity) return false;
    for (size_t i = 0; i < size; ++i) {
        const char ch = id[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' ||
              ch == '-' || ch == '.'))
            return false;
    }
    return true;
}
cJSON *MediaRefForTemp(const char *platform, const char *user, const char *stored, const char *uri) {
    const TempFile *file = TempStoreGet(stored);
    if (!file) return nullptr;
    cJSON *media = cJSON_CreateObject();
    if (!media) return nullptr;
    char owner[256];
    snprintf(owner, sizeof(owner), "%s:%s", platform, user);
    cJSON_AddStringToObject(media, "uri", uri);
    cJSON_AddStringToObject(media, "owner_login", owner);
    cJSON_AddStringToObject(
        media, "mime", file->content_type && *file->content_type ? file->content_type : "application/octet-stream");
    cJSON_AddStringToObject(media, "filename", file->original && *file->original ? file->original : stored);
    cJSON_AddNumberToObject(media, "size_bytes", static_cast<double>(file->size));
    if (file->sha256 && *file->sha256) cJSON_AddStringToObject(media, "sha256", file->sha256);
    cJSON_AddNumberToObject(media, "max_bytes", static_cast<double>(1ull << 30));
    cJSON_AddBoolToObject(media, "streaming", true);
    cJSON_AddBoolToObject(media, "range", true);
    cJSON_AddNumberToObject(media, "ttl_ms", static_cast<double>(file->ttl_ms));
    cJSON_AddNumberToObject(media, "expires_at_ms", static_cast<double>(file->expires_at_ms));
    return media;
}

void AddUploadResult(cJSON *result, const char *platform, const char *user, const char *field, const char *stored) {
    char url[512];
    snprintf(url, sizeof(url), "internal:%s/%s/_tmp/%s", platform, user, stored);
    cJSON_AddStringToObject(result, field, url);
    cJSON *media = MediaRefForTemp(platform, user, stored, url);
    if (media) {
        char media_key[128];
        snprintf(media_key, sizeof(media_key), "%s__media", field);
        cJSON_AddItemToObject(result, media_key, media);
    }
    cJSON *files = cJSON_GetObjectItemCaseSensitive(result, "files");
    if (!cJSON_IsObject(files)) {
        files = cJSON_AddObjectToObject(result, "files");
    }
    if (files) {
        cJSON *entry = cJSON_CreateObject();
        if (entry) {
            cJSON_AddStringToObject(entry, "url", url);
            cJSON *copy = MediaRefForTemp(platform, user, stored, url);
            if (copy) cJSON_AddItemToObject(entry, "media", copy);
            cJSON_AddItemToObject(files, field, entry);
        }
    }
}

void Upload(Client &c, const char *platform, const char *user, const Multipart *uploads) {
    if (!uploads || !uploads->count || !ValidLoginPart(platform) || !ValidLoginPart(user)) {
        Reply(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_upload", "invalid upload"));
        return;
    }
    if (!TempStoreAvailable()) {
        Reply(c, 501, "Not Implemented", ERROR_TEMP_BODY("upload_unavailable", "upload temp store unavailable"));
        return;
    }
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        Reply(c, 500, "Internal Server Error", ERROR_BODY("internal_error", "internal error"));
        return;
    }
    for (size_t i = 0; i < uploads->count; ++i) {
        const Part &part = uploads->parts[i];
        char name[160];
        if (!TempStorePut(part.filename, part.content_type, part.data, part.size, name, sizeof(name))) {
            cJSON_Delete(result);
            Reply(c, 500, "Internal Server Error", ERROR_BODY("upload_failed", "upload failed"));
            return;
        }
        AddUploadResult(result, platform, user, part.name, name);
    }
    char *text = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    Reply(c, text ? 200 : 500, text ? "OK" : "Internal Server Error", text ? text : "{}");
    free(text);
}
void Signal(Client &c, const char *data, size_t size, const Config &config, Hub *hub) {
    if (!Utf8(data, size)) {
        Close(c, 1007);
        return;
    }
    cJSON *root = Json(data, size);
    if (!root) {
        Close(c, 4000);
        return;
    }
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(root, "op");
    const cJSON *body = cJSON_GetObjectItemCaseSensitive(root, "body");
    if (!cJSON_IsNumber(op)) {
        Close(c, 4000);
    } else if (op->valuedouble == 3 && !c.identified && cJSON_IsObject(body)) {
        const cJSON *token = cJSON_GetObjectItemCaseSensitive(body, "token");
        const cJSON *resume_field = cJSON_GetObjectItemCaseSensitive(body, "resume_after");
        const cJSON *after_field = cJSON_GetObjectItemCaseSensitive(body, "after_sequence");
        const cJSON *sn_field = cJSON_GetObjectItemCaseSensitive(body, "sn");
        const cJSON *session_field = cJSON_GetObjectItemCaseSensitive(body, "session_id");
        if (!cJSON_IsString(token) || !EqualToken(config.token, token->valuestring)) {
            Close(c, 4004);
        } else {
            auto valid_cursor = [](const cJSON *value) {
                return !value ||
                       (cJSON_IsNumber(value) && isfinite(value->valuedouble) && value->valuedouble >= 0 &&
                        value->valuedouble <= 9007199254740991.0 && floor(value->valuedouble) == value->valuedouble);
            };
            if (!valid_cursor(resume_field) || !valid_cursor(after_field) || !valid_cursor(sn_field)) {
                Close(c, 4000);
            } else if (session_field && !cJSON_IsString(session_field)) {
                Close(c, 4000);
            } else {
                const cJSON *cursor_field = resume_field ? resume_field : after_field ? after_field : sn_field;
                const bool has_resume = cursor_field != nullptr;
                const uint64_t cursor = has_resume ? static_cast<uint64_t>(cursor_field->valuedouble) : 0;
                bool session_match = true;
                if (session_field && strcmp(session_field->valuestring, SessionId(hub))) session_match = false;
                bool accepted = has_resume && session_match && CanResume(hub, cursor);
                if (has_resume && cursor > Latest(hub)) accepted = false;
                c.identified = true;
                c.deadline = Now() + kHeartbeatTimeoutMs;
                c.next_ping = Now() + kHeartbeatMs;
                c.replay_until = Latest(hub);
                c.cursor = accepted ? cursor : Latest(hub);
                cJSON *cap = BuildCapabilityObject(hub);
                cJSON *ready_body = ReadyBody(hub, cap, has_resume, accepted, cursor);
                cJSON_Delete(cap);
                char *ready = ready_body ? Envelope(4, ready_body) : nullptr;
                cJSON_Delete(ready_body);
                if (ready) {
                    Frame(c, 1, ready, strlen(ready));
                    free(ready);
                } else {
                    Close(c, 1011);
                }
            }
        }
    } else if (op->valuedouble == 1 && c.identified) {
        c.deadline = Now() + kHeartbeatTimeoutMs;
        g_last_pong_ms = WallMs();
        static const char kPong[] = "{\"op\":2,\"body\":{}}";
        Frame(c, 1, kPong, sizeof(kPong) - 1);
    } else if (op->valuedouble == 2 && c.identified) {
        c.deadline = Now() + kHeartbeatTimeoutMs;
        g_ws_pongs++;
        g_last_pong_ms = WallMs();
    } else {
        Close(c, 4000);
    }
    cJSON_Delete(root);
}
void WebSocket(Client &c, const Config &config, Hub *hub) {
    // Bound work per client per iteration, including coalesced small frames.
    for (int budget = 0; budget < 32 && c.fd >= 0 && !c.closing; ++budget) {
        if (c.used < 2) return;
        const auto *bytes = reinterpret_cast<const unsigned char *>(c.input);
        const unsigned op = bytes[0] & 15;
        const bool fin = (bytes[0] & 0x80) != 0;
        uint64_t size = bytes[1] & 127;
        size_t header = 2;
        if ((bytes[0] & 0x70) || !(bytes[1] & 0x80) ||
            (op != 0 && op != 1 && op != 2 && op != 8 && op != 9 && op != 10)) {
            Close(c, 1002);
            return;
        }
        if (op >= 8 && (!fin || size > 125)) {
            Close(c, 1002);
            return;
        }
        if (size == 126) {
            if (c.used < 4) return;
            size = (unsigned(bytes[2]) << 8) | bytes[3];
            header = 4;
            if (size < 126) {
                Close(c, 1002);
                return;
            }
        } else if (size == 127) {
            if (c.used < 10) return;
            if (bytes[2] & 128) {
                Close(c, 1002);
                return;
            }
            size = 0;
            for (int i = 2; i < 10; ++i) size = (size << 8) | bytes[i];
            header = 10;
            if (size < 65536) {
                Close(c, 1002);
                return;
            }
        }
        if (size > kMessage) {
            Close(c, 1009);
            return;
        }
        if (c.used < header + 4 + size) return;
        char *payload = c.input + header + 4;
        for (size_t i = 0; i < size; ++i) payload[i] ^= c.input[header + i % 4];
        if (op == 8) {
            if (size == 1) {
                Close(c, 1002);
                return;
            }
            if (size >= 2) {
                const auto *p = reinterpret_cast<unsigned char *>(payload);
                const unsigned code = unsigned(p[0]) << 8 | p[1];
                if (!(code >= 3000 && code <= 4999) &&
                    !(code >= 1000 && code <= 1014 && code != 1004 && code != 1005 && code != 1006)) {
                    Close(c, 1002);
                    return;
                }
                if (!Utf8(payload + 2, size - 2)) {
                    Close(c, 1007);
                    return;
                }
            }
            Frame(c, 8, payload, size);
            c.closing = true;
            c.deadline = Now() + 1000;
        } else if (op == 9)
            Frame(c, 10, payload, size);
        else if (op == 10) { /* Transport pong does not replace Satori PING. */
        } else if (op == 2) {
            Close(c, 1003);
            return;
        } else {
            if ((op == 0 && !c.fragmented) || (op == 1 && c.fragmented)) {
                Close(c, 1002);
                return;
            }
            if (size > kMessage - c.fragments) {
                Close(c, 1009);
                return;
            }
            memcpy(c.message + c.fragments, payload, size);
            c.fragments += size;
            c.fragmented = !fin;
            if (fin) {
                c.message[c.fragments] = 0;
                Signal(c, c.message, c.fragments, config, hub);
                c.fragments = 0;
            }
        }
        // A Drop inside Frame/Signal frees the buffers, so nothing below may touch them.
        if (c.fd < 0 || !c.input) return;
        const size_t consumed = header + 4 + size;
        memmove(c.input, c.input + consumed, c.used - consumed);
        c.used -= consumed;
    }
}
// Feeds what has arrived of a streamed upload body to its parser and answers when it is over.
void UploadPump(Client &c) {
    UploadJob *job = c.upload;
    const UploadState state = UploadFeed(job->stream, c.input, c.used);
    c.used = 0;
    if (state == UploadState::More) {
        c.deadline = Now() + kRequestMs;
        return;
    }
    if (state == UploadState::Bad) {
        Reply(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_upload", "invalid upload"));
        UploadFree(job);
        c.upload = nullptr;
        return;
    }
    if (state == UploadState::Failed) {
        Reply(c, 500, "Internal Server Error", ERROR_BODY("upload_failed", "upload failed"));
        UploadFree(job);
        c.upload = nullptr;
        return;
    }
    cJSON *result = cJSON_CreateObject();
    bool ok = result != nullptr;
    for (size_t i = 0; ok && i < UploadCount(job->stream); ++i) {
        AddUploadResult(result, job->platform, job->user, UploadField(job->stream, i),
                        UploadStoredName(job->stream, i));
    }
    char *text = ok ? cJSON_PrintUnformatted(result) : nullptr;
    Reply(c, text ? 200 : 500, text ? "OK" : "Internal Server Error", text ? text : "{}");
    free(text);
    cJSON_Delete(result);
    UploadFree(job);
    c.upload = nullptr;
}
// A request head, parsed in place inside a scratch copy of the bytes that have arrived.
struct Head {
    struct Field {
        char *name, *value;
    };
    char text[kHeader + 1];
    char *method, *path, *query;
    Field fields[32];
    int count;
    size_t length; // head bytes in the input buffer, blank line included

    const char *Get(const char *name) const {
        for (int i = 0; i < count; ++i)
            if (!strcasecmp(fields[i].name, name)) return fields[i].value;
        return "";
    }
};
bool HeaderToken(const char *list, const char *token) {
    const size_t n = strlen(token);
    while (*list) {
        while (*list == ' ' || *list == '\t' || *list == ',') ++list;
        const char *end = strchr(list, ',');
        if (!end) end = list + strlen(list);
        const char *trim = end;
        while (trim > list && (trim[-1] == ' ' || trim[-1] == '\t')) --trim;
        if (static_cast<size_t>(trim - list) == n && strncasecmp(list, token, n) == 0) return true;
        list = end;
    }
    return false;
}
void Bad(Client &c) { Reply(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_request", "invalid request")); }
// Answers 400 and reports "stop" to the caller in one expression.
bool Refuse(Client &c) {
    Bad(c);
    return false;
}
void TooLarge(Client &c) {
    Reply(c, 413, "Content Too Large", ERROR_INVALID_TARGET_BODY("payload_too_large", "payload too large"));
}
void OutOfMemory(Client &c) { Reply(c, 503, "Service Unavailable", ERROR_BODY("out_of_memory", "out of memory")); }
// Prints `value` (borrowed) as a 200 body; a failed print answers 500.
void ReplyJson(Client &c, const cJSON *value) {
    char *text = value ? cJSON_PrintUnformatted(value) : nullptr;
    Reply(c, text ? 200 : 500, text ? "OK" : "Internal Server Error", text ? text : "{}");
    free(text);
}
// Same, for a result object the handler built (null: it could not even be allocated).
void ReplyOwned(Client &c, cJSON *result) {
    if (!result) {
        Reply(c, 500, "Internal Server Error", ERROR_BODY("internal_error", "internal error"));
        return;
    }
    ReplyJson(c, result);
    cJSON_Delete(result);
}
// Bearer token check; answers 401 / 403 itself and returns false when it fails.
bool QueryToken(const char *query, char *out, size_t capacity) {
    if (!query || !*query) return false;
    for (const char *p = query; *p;) {
        const char *end = strchr(p, '&');
        if (!end) end = p + strlen(p);
        const char *eq = static_cast<const char *>(memchr(p, '=', static_cast<size_t>(end - p)));
        const size_t key_size = eq ? static_cast<size_t>(eq - p) : static_cast<size_t>(end - p);
        if (key_size == 12 && !strncmp(p, "access_token", 12)) {
            const char *value = eq ? eq + 1 : end;
            const size_t n = static_cast<size_t>(end - value);
            if (n == 0 || n >= capacity) return false;
            memcpy(out, value, n);
            out[n] = 0;
            return true;
        }
        p = *end ? end + 1 : end;
    }
    return false;
}
bool Authorize(Client &c, const Config &config, const char *auth, const char *query = nullptr) {
    if (!*auth) {
        char token[160] = {};
        if (QueryToken(query, token, sizeof(token))) {
            if (!EqualToken(config.token, token)) {
                Reply(c, 403, "Forbidden", ERROR_PERMISSION_BODY("invalid_token", "invalid token"));
                return false;
            }
            return true;
        }
        Reply(c, 401, "Unauthorized", ERROR_PERMISSION_BODY("missing_token", "missing token"));
        return false;
    }
    if (strncasecmp(auth, "Bearer ", 7) || !EqualToken(config.token, auth + 7)) {
        Reply(c, 403, "Forbidden", ERROR_PERMISSION_BODY("invalid_token", "invalid token"));
        return false;
    }
    return true;
}
// The login named by Satori-Platform / Satori-User-ID; answers 400 / 403 itself when there is none.
const cJSON *ResolveLogin(Client &c, Hub *hub, const Head &head) {
    const char *platform = head.Get("Satori-Platform"), *user = head.Get("Satori-User-ID");
    const cJSON *logins = cJSON_GetObjectItemCaseSensitive(Meta(hub), "logins");
    if (!*platform && !*user) {
        if (logins && cJSON_GetArraySize(logins) == 1) return cJSON_GetArrayItem(logins, 0);
        Reply(c, 403, "Forbidden", ERROR_PERMISSION_BODY("login_not_found", "login selector required"));
        return nullptr;
    }
    const cJSON *match = nullptr;
    for (const cJSON *p = logins ? logins->child : nullptr; p; p = p->next) {
        const cJSON *pf = cJSON_GetObjectItemCaseSensitive(p, "platform");
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(p, "user"), "id");
        if (!cJSON_IsString(id)) continue;
        if (*platform && (!cJSON_IsString(pf) || strcmp(pf->valuestring, platform))) continue;
        if (*user && strcmp(id->valuestring, user)) continue;
        if (match) {
            Reply(c, 403, "Forbidden", ERROR_PERMISSION_BODY("login_not_found", "ambiguous login selector"));
            return nullptr;
        }
        match = p;
    }
    if (!match) Reply(c, 403, "Forbidden", ERROR_PERMISSION_BODY("login_not_found", "login not found"));
    return match;
}
bool LoginOnline(const cJSON *login) { return cJSON_GetObjectItemCaseSensitive(login, "status")->valuedouble == 1; }
bool LoginServes(const cJSON *login, const char *method) {
    const cJSON *features = cJSON_GetObjectItemCaseSensitive(login, "features");
    for (const cJSON *f = features ? features->child : nullptr; f; f = f->next)
        if (cJSON_IsString(f) && !strcmp(f->valuestring, method)) return true;
    return false;
}
bool MultipartType(const char *type) {
    return !strncasecmp(type, "multipart/form-data;", 20) && strstr(type, "boundary=");
}
void SendContinue(Client &c) {
    static const char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
    c.continued = true;
    Queue(c, interim, sizeof(interim) - 1);
}
// Reads the request head out of the input buffer. False when it is still incomplete or was
// refused (the refusal has already been answered).
bool ReadHead(Client &c, Head *head) {
    c.input[c.used] = 0;
    const char *end = static_cast<const char *>(memmem(c.input, c.used, "\r\n\r\n", 4));
    if (!end) {
        if (c.used >= kHeader)
            Reply(c, 431, "Request Header Fields Too Large",
                  ERROR_INVALID_TARGET_BODY("headers_too_large", "request headers too large"));
        return false;
    }
    const size_t length = end - c.input + 4;
    if (length > kHeader) {
        Reply(c, 431, "Request Header Fields Too Large",
              ERROR_INVALID_TARGET_BODY("headers_too_large", "request headers too large"));
        return false;
    }
    memcpy(head->text, c.input, length);
    head->text[length] = 0;
    head->length = length;
    head->count = 0;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char ch = head->text[i];
        if ((ch < 32 && ch != '\r' && ch != '\n' && ch != '\t') || ch == 127) return Refuse(c);
    }
    char *line_end = strstr(head->text, "\r\n");
    if (!line_end) return Refuse(c);
    *line_end = 0;
    char *method = head->text, *path = strchr(method, ' ');
    if (!path) return Refuse(c);
    *path++ = 0;
    char *version = strchr(path, ' ');
    if (!version) return Refuse(c);
    *version++ = 0;
    if (!*method || *path != '/' || strchr(path, '\t') || strcmp(version, "HTTP/1.1")) return Refuse(c);
    head->method = method;
    head->path = path;
    head->query = strchr(path, '?');
    if (head->query) *head->query++ = 0;
    for (char *p = line_end + 2; *p != '\r';) {
        line_end = strstr(p, "\r\n");
        if (!line_end || head->count == 32) return Refuse(c);
        *line_end = 0;
        char *value = strchr(p, ':');
        if (!value || value == p) return Refuse(c);
        *value++ = 0;
        for (const char *key = p; *key; ++key)
            if (!((*key >= 'a' && *key <= 'z') || (*key >= 'A' && *key <= 'Z') || (*key >= '0' && *key <= '9') ||
                  strchr("!#$%&'*+-.^_`|~", *key)))
                return Refuse(c);
        while (*value == ' ' || *value == '\t') ++value;
        char *tail = line_end;
        while (tail > value && (tail[-1] == ' ' || tail[-1] == '\t')) *--tail = 0;
        for (int i = 0; i < head->count; ++i)
            if (!strcasecmp(head->fields[i].name, p)) return Refuse(c);
        for (const char *v = value; *v; ++v)
            if ((static_cast<unsigned char>(*v) < 32 && *v != '\t') || *v == 127) return Refuse(c);
        if (!strcasecmp(p, "Content-Length") && !*value) return Refuse(c);
        head->fields[head->count++] = {p, value};
        p = line_end + 2;
    }
    return true;
}
// Content-Length as a number, bounded by the largest body any route accepts.
bool ParseLength(Client &c, const char *text, uint64_t *out) {
    uint64_t announced = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return Refuse(c);
        announced = announced * 10 + static_cast<uint64_t>(*p - '0');
        if (announced > kUploadStreamMax) {
            TooLarge(c);
            return false;
        }
    }
    *out = announced;
    return true;
}
// upload.create with a body bigger than one JSON message: everything that could refuse the
// request is checked now, from the headers alone, so a refused upload costs no body at all (the
// connection closes with the answer). Then the body is streamed to the temp store as it arrives.
void StartUpload(Client &c, const Config &config, Hub *hub, const Head &head, uint64_t announced, bool wants_continue) {
    if (!Authorize(c, config, head.Get("Authorization"), head.query)) return;
    if (strcmp(head.method, "POST")) {
        Reply(c, 405, "Method Not Allowed", ERROR_UNSUPPORTED_BODY("method_not_allowed", "method not allowed"));
        return;
    }
    const char *content_type = head.Get("Content-Type");
    if (!MultipartType(content_type)) {
        Reply(c, 415, "Unsupported Media Type",
              ERROR_UNSUPPORTED_BODY("unsupported_media_type", "expected application/json"));
        return;
    }
    const cJSON *login = ResolveLogin(c, hub, head);
    if (!login) return;
    if (!LoginOnline(login)) {
        Reply(c, 503, "Service Unavailable", ERROR_TEMP_BODY("login_offline", "login offline"));
        return;
    }
    if (!LoginServes(login, "upload.create")) {
        Reply(c, 404, "Not Found", ERROR_UNSUPPORTED_BODY("unsupported_method", "unsupported method"));
        return;
    }
    if (!TempStoreAvailable()) {
        Reply(c, 501, "Not Implemented", ERROR_TEMP_BODY("upload_unavailable", "upload temp store unavailable"));
        return;
    }
    const cJSON *lp = cJSON_GetObjectItemCaseSensitive(login, "platform");
    const cJSON *lu = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(login, "user"), "id");
    const char *platform = head.Get("Satori-Platform"), *user = head.Get("Satori-User-ID");
    if (!*platform && cJSON_IsString(lp)) platform = lp->valuestring;
    if (!*user && cJSON_IsString(lu)) user = lu->valuestring;
    if (!ValidLoginPart(platform, sizeof(UploadJob::platform)) || !ValidLoginPart(user, sizeof(UploadJob::user))) {
        Reply(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_upload", "invalid upload"));
        return;
    }
    auto *job = static_cast<UploadJob *>(calloc(1, sizeof(UploadJob)));
    if (!job) {
        OutOfMemory(c);
        return;
    }
    job->stream = UploadBegin(content_type, announced);
    if (!job->stream) {
        free(job);
        Reply(c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_upload", "invalid upload"));
        return;
    }
    snprintf(job->platform, sizeof(job->platform), "%s", platform);
    snprintf(job->user, sizeof(job->user), "%s", user);
    c.upload = job;
    c.deadline = Now() + kRequestMs;
    // The body starts right behind the headers; whatever already arrived is the first chunk.
    memmove(c.input, c.input + head.length, c.used - head.length);
    c.used -= head.length;
    if (wants_continue && !c.continued && !c.used) SendContinue(c);
    if (c.used) UploadPump(c);
}
// Everything but the two routes that can carry a picture keeps the small JSON limit
// (message.create takes an <img src="data:..."> inline, upload.create takes multipart). A
// large body is only buffered for a caller that has already proven it holds the token.
bool AdmitLargeBody(Client &c, const Config &config, const Head &head, size_t body_size) {
    if (strcmp(head.path, "/v1/upload.create") && strcmp(head.path, "/v1/message.create")) {
        TooLarge(c);
        return false;
    }
    if (!Authorize(c, config, head.Get("Authorization"), head.query)) return false;
    const size_t need = head.length + body_size + 1;
    if (need > c.input_capacity) {
        char *grown = static_cast<char *>(realloc(c.input, need));
        if (!grown) {
            OutOfMemory(c);
            return false;
        }
        c.input = grown;
        c.input_capacity = need;
    }
    return true;
}
// GET /v1/events: the WebSocket upgrade.
void Events(Client &c, const Head &head, size_t body_size) {
    if (strcmp(head.method, "GET")) {
        Reply(c, 405, "Method Not Allowed", ERROR_UNSUPPORTED_BODY("method_not_allowed", "method not allowed"), "GET");
        return;
    }
    if (body_size || strcasecmp(head.Get("Upgrade"), "websocket") || !HeaderToken(head.Get("Connection"), "upgrade") ||
        strcmp(head.Get("Sec-WebSocket-Version"), "13") || !WebSocketKey(head.Get("Sec-WebSocket-Key"))) {
        Bad(c);
        return;
    }
    char accept[29], response[256];
    WebSocketAccept(head.Get("Sec-WebSocket-Key"), accept);
    const int n = snprintf(response, sizeof(response),
                           "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                           "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
                           accept);
    c.message = static_cast<char *>(malloc(kMessage + 1));
    if (!c.message) {
        OutOfMemory(c);
        return;
    }
    if (!Queue(c, response, n)) return;
    c.ws = true;
    g_client_count = g_client_count + 1;
    NotifyStateChanged();
    c.deadline = Now() + kRequestMs;
    memmove(c.input, c.input + head.length, c.used - head.length);
    c.used -= head.length;
}
// GET|HEAD /v1/proxy/{url}: the public resource route, no token.
void ProxyRoute(Client &c, Hub *hub, const Head &head, size_t body_size) {
    const bool only_head = !strcmp(head.method, "HEAD");
    if (strcmp(head.method, "GET") && !only_head) {
        Reply(c, 405, "Method Not Allowed", ERROR_UNSUPPORTED_BODY("method_not_allowed", "method not allowed"),
              "GET, HEAD");
        return;
    }
    if (body_size) {
        Bad(c);
        return;
    }
    Proxy(c, hub, head.path + 10, head.Get("Range"), only_head);
}

// Everything an authenticated POST handler works with.
struct Exchange {
    Client &c;
    Hub *hub;
    const Backend *backend;
    WebHooks *hooks;
    const Head &head;
    const cJSON *body; // null for multipart methods
};
static cJSON *BuildCapabilityObject(Hub *hub) {
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return nullptr;
    if (g_status_provider) g_status_provider(obj, true);
    // Remove legacy/platform aliases; capability snapshot is strictly contract-shaped.
    static const char *const kAllowed[] = {"digest", "version",          "updated_at_ms",     "methods",
                                           "events", "elements",         "actions",           "unsupported",
                                           "limits", "platform_profile", "platform_extension"};
    for (cJSON *child = obj->child, *next = nullptr; child; child = next) {
        next = child->next;
        bool keep = false;
        for (const char *key : kAllowed)
            if (child->string && !strcmp(child->string, key)) {
                keep = true;
                break;
            }
        if (!keep) {
            cJSON_DetachItemViaPointer(obj, child);
            cJSON_Delete(child);
        }
    }
    if (!cJSON_GetObjectItemCaseSensitive(obj, "methods")) {
        cJSON *methods = cJSON_CreateArray();
        const cJSON *logins = cJSON_GetObjectItemCaseSensitive(Meta(hub), "logins");
        const cJSON *features =
            logins && logins->child ? cJSON_GetObjectItemCaseSensitive(logins->child, "features") : nullptr;
        for (const cJSON *f = features ? features->child : nullptr; f; f = f->next)
            if (cJSON_IsString(f) && strcmp(f->valuestring, "guild.plain"))
                cJSON_AddItemToArray(methods, cJSON_CreateString(f->valuestring));
        cJSON_AddItemToObject(obj, "methods", methods);
    }
    if (!cJSON_GetObjectItemCaseSensitive(obj, "events")) cJSON_AddItemToObject(obj, "events", cJSON_CreateArray());
    if (!cJSON_GetObjectItemCaseSensitive(obj, "elements")) cJSON_AddItemToObject(obj, "elements", cJSON_CreateArray());
    if (!cJSON_GetObjectItemCaseSensitive(obj, "actions")) cJSON_AddItemToObject(obj, "actions", cJSON_CreateArray());
    if (!cJSON_GetObjectItemCaseSensitive(obj, "unsupported"))
        cJSON_AddItemToObject(obj, "unsupported", cJSON_CreateArray());
    if (!cJSON_GetObjectItemCaseSensitive(obj, "limits")) {
        cJSON *limits = cJSON_CreateObject();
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
        cJSON_AddNumberToObject(limits, "heartbeat_ms", kHeartbeatMs);
        cJSON_AddItemToObject(obj, "limits", limits);
    }
    if (!cJSON_GetObjectItemCaseSensitive(obj, "platform_profile")) {
        cJSON *profile = cJSON_CreateObject();
        cJSON_AddStringToObject(profile, "platform", "wechat");
        cJSON_AddStringToObject(profile, "adapter", "satori-wx");
        cJSON_AddItemToObject(obj, "platform_profile", profile);
    }
    cJSON *extension = cJSON_GetObjectItemCaseSensitive(obj, "platform_extension");
    if (!cJSON_IsObject(extension)) {
        cJSON_Delete(extension ? extension : nullptr);
        if (extension) cJSON_DetachItemViaPointer(obj, extension);
        extension = cJSON_AddObjectToObject(obj, "platform_extension");
    }
    if (extension) {
        auto set_bool = [&](const char *name, bool value) {
            cJSON_DeleteItemFromObjectCaseSensitive(extension, name);
            cJSON_AddBoolToObject(extension, name, value);
        };
        cJSON_DeleteItemFromObjectCaseSensitive(extension, "webhooks");
        cJSON_AddNumberToObject(extension, "webhooks", static_cast<double>(WebHookCount(g_hooks)));
        set_bool("webhook", true);
        set_bool("proxy", true);
        set_bool("upload", TempStoreAvailable());
        set_bool("wechat_backend", g_backend != nullptr);
    }
    if (!cJSON_GetObjectItemCaseSensitive(obj, "version")) cJSON_AddNumberToObject(obj, "version", 1);
    if (!cJSON_GetObjectItemCaseSensitive(obj, "updated_at_ms")) {
        static const double fallback_updated = static_cast<double>(WallMs());
        cJSON_AddNumberToObject(obj, "updated_at_ms", fallback_updated);
    }
    char digest[65] = {};
    CapabilityDigest(obj, digest);
    cJSON_DeleteItemFromObjectCaseSensitive(obj, "digest");
    cJSON_AddStringToObject(obj, "digest", digest);
    return obj;
}

static void AddCapabilitySummary(cJSON *target, Hub *hub) {
    cJSON *cap = BuildCapabilityObject(hub);
    if (!cap) return;
    cJSON *summary = cJSON_CreateObject();
    if (!summary) {
        cJSON_Delete(cap);
        return;
    }
    const cJSON *digest = cJSON_GetObjectItemCaseSensitive(cap, "digest");
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(cap, "version");
    const cJSON *updated = cJSON_GetObjectItemCaseSensitive(cap, "updated_at_ms");
    if (cJSON_IsString(digest)) cJSON_AddStringToObject(summary, "digest", digest->valuestring);
    if (cJSON_IsNumber(version)) cJSON_AddNumberToObject(summary, "version", version->valuedouble);
    if (cJSON_IsNumber(updated)) cJSON_AddNumberToObject(summary, "updated_at_ms", updated->valuedouble);
    cJSON_AddItemToObject(target, "capabilities", summary);
    cJSON_Delete(cap);
}

static void FillCommonStatus(cJSON *result, Hub *hub, bool health, const Backend *backend) {
    char self_id[160] = {};
    char self_name[160] = {};
    const bool has_online = PrimaryLogin(self_id, sizeof(self_id), self_name, sizeof(self_name));
    bool enabled = ModuleEnabled();
    bool ready = ServerReady();
    bool listening = ready;
    cJSON_AddStringToObject(result, "contract", "satori-link/v1");
    cJSON_AddStringToObject(result, "adapter", "satori-wx");
    cJSON_AddStringToObject(result, "platform", "wechat");
    cJSON_AddStringToObject(result, "version", SATORI_WX_VERSION);
    cJSON_AddBoolToObject(result, "enabled", enabled);
    cJSON_AddBoolToObject(result, "ready", ready);
    cJSON_AddBoolToObject(result, "online", has_online);
    cJSON_AddBoolToObject(result, "listening", listening);
    cJSON_AddStringToObject(result, "auth_mode", g_has_token ? "bearer" : "disabled");
    cJSON_AddStringToObject(result, "self_id", self_id);
    cJSON_AddNumberToObject(result, "uptime_ms",
                            static_cast<double>(WallMs() > g_started_epoch_ms ? WallMs() - g_started_epoch_ms : 0));
    if (health) {
        cJSON_AddBoolToObject(result, "ok", ready && has_online);
        cJSON *tmp = cJSON_CreateObject();
        if (tmp) {
            if (g_status_provider) g_status_provider(tmp, false);
            cJSON *send = cJSON_GetObjectItemCaseSensitive(tmp, "send");
            cJSON *copy = send ? cJSON_Duplicate(send, true) : nullptr;
            if (copy) cJSON_AddItemToObject(result, "send", copy);
            cJSON_Delete(tmp);
        }
        cJSON *send = cJSON_GetObjectItemCaseSensitive(result, "send");
        if (!send) send = cJSON_AddObjectToObject(result, "send");
        if (send) {
            if (!cJSON_GetObjectItemCaseSensitive(send, "sent")) cJSON_AddNumberToObject(send, "sent", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "failed")) cJSON_AddNumberToObject(send, "failed", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "rejected")) cJSON_AddNumberToObject(send, "rejected", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "unknown")) cJSON_AddNumberToObject(send, "unknown", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "outcome_unknown"))
                cJSON_AddNumberToObject(send, "outcome_unknown", 0);
        }
    } else {
        // Legacy top-level fields kept for the module admin page.
        cJSON_AddStringToObject(result, "version", SATORI_WX_VERSION);
        cJSON_AddBoolToObject(result, "native", true);
        cJSON_AddNumberToObject(result, "pid", static_cast<double>(getpid()));
        cJSON_AddStringToObject(result, "backend", backend ? "attached" : "unavailable");
        cJSON_AddBoolToObject(result, "event_replay", true);
        cJSON_AddNumberToObject(result, "replay_capacity", static_cast<double>(kHistory));
        cJSON_AddNumberToObject(result, "standard_methods", static_cast<double>(kMethodCount));
        cJSON_AddNumberToObject(result, "sequence", static_cast<double>(Latest(hub)));
    }
    cJSON *session = cJSON_CreateObject();
    if (session) {
        cJSON_AddStringToObject(session, "id", SessionId(hub));
        cJSON_AddNumberToObject(session, "epoch", static_cast<double>(SessionEpoch(hub)));
        cJSON_AddNumberToObject(session, "sequence", static_cast<double>(Latest(hub)));
        cJSON_AddItemToObject(result, "session", session);
    }
    AddCapabilitySummary(result, hub);
    if (!health) {
        if (g_status_provider) g_status_provider(result, false);
        cJSON *send = cJSON_GetObjectItemCaseSensitive(result, "send");
        if (!send) {
            send = cJSON_CreateObject();
            cJSON_AddItemToObject(result, "send", send);
        }
        if (send) {
            if (!cJSON_GetObjectItemCaseSensitive(send, "sent")) cJSON_AddNumberToObject(send, "sent", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "failed")) cJSON_AddNumberToObject(send, "failed", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "rejected")) cJSON_AddNumberToObject(send, "rejected", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "unknown")) cJSON_AddNumberToObject(send, "unknown", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "outcome_unknown"))
                cJSON_AddNumberToObject(send, "outcome_unknown", 0);
            if (!cJSON_GetObjectItemCaseSensitive(send, "accepted"))
                cJSON_AddNumberToObject(send, "accepted",
                                        cJSON_GetObjectItemCaseSensitive(send, "sent")
                                            ? cJSON_GetObjectItemCaseSensitive(send, "sent")->valuedouble
                                            : 0);
        }
        cJSON *events = cJSON_GetObjectItemCaseSensitive(result, "events");
        if (!events) {
            events = cJSON_CreateObject();
            cJSON_AddItemToObject(result, "events", events);
        }
        if (events) {
            cJSON_AddNumberToObject(events, "sequence", static_cast<double>(Latest(hub)));
            cJSON_AddNumberToObject(events, "emitted",
                                    cJSON_GetObjectItemCaseSensitive(events, "emitted")
                                        ? cJSON_GetObjectItemCaseSensitive(events, "emitted")->valuedouble
                                        : 0);
            cJSON_AddNumberToObject(events, "clients", static_cast<double>(g_client_count));
            cJSON_AddNumberToObject(events, "replay", static_cast<double>(HistorySize(hub)));
            if (!cJSON_GetObjectItemCaseSensitive(events, "dropped")) cJSON_AddNumberToObject(events, "dropped", 0);
            cJSON_AddNumberToObject(events, "heartbeat_ms", static_cast<double>(kHeartbeatMs));
        }
        cJSON *heartbeat = cJSON_CreateObject();
        if (heartbeat) {
            cJSON_AddNumberToObject(heartbeat, "interval_ms", static_cast<double>(kHeartbeatMs));
            cJSON_AddNumberToObject(heartbeat, "pings", static_cast<double>(g_ws_pings));
            cJSON_AddNumberToObject(heartbeat, "pongs", static_cast<double>(g_ws_pongs));
            cJSON_AddNumberToObject(heartbeat, "reaped", static_cast<double>(g_ws_reaped));
            cJSON_AddNumberToObject(heartbeat, "last_pong_ms", static_cast<double>(g_last_pong_ms));
            cJSON_AddItemToObject(result, "heartbeat", heartbeat);
        }
        TempStoreStats ts{};
        TempStoreStatsGet(&ts);
        cJSON *media = cJSON_CreateObject();
        if (media) {
            cJSON_AddNumberToObject(media, "uploaded", static_cast<double>(ts.uploaded));
            cJSON_AddNumberToObject(media, "served", static_cast<double>(ts.served));
            cJSON_AddNumberToObject(media, "bytes_served", static_cast<double>(ts.bytes_served));
            cJSON_AddNumberToObject(media, "evicted", static_cast<double>(ts.evicted));
            cJSON_AddNumberToObject(media, "rejected", static_cast<double>(ts.rejected));
            cJSON_AddNumberToObject(media, "expired", static_cast<double>(ts.expired));
            cJSON_AddNumberToObject(media, "live_files", static_cast<double>(ts.live_files));
            cJSON_AddNumberToObject(media, "live_bytes", static_cast<double>(ts.live_bytes));
            cJSON_AddNumberToObject(media, "ttl_ms", 300000);
            cJSON_AddNumberToObject(media, "max_bytes", static_cast<double>(1ull << 30));
            cJSON_AddBoolToObject(media, "streaming", true);
            cJSON_AddBoolToObject(media, "range", true);
            cJSON_AddItemToObject(result, "media", media);
        }
        cJSON *queue = cJSON_CreateObject();
        if (queue) {
            pthread_mutex_lock(&g_rpc_mu);
            const int depth = g_rpc_count;
            pthread_mutex_unlock(&g_rpc_mu);
            cJSON_AddNumberToObject(queue, "depth", static_cast<double>(depth));
            cJSON_AddNumberToObject(queue, "max_depth", static_cast<double>(kRpcJobs));
            cJSON_AddNumberToObject(queue, "timeout_ms", static_cast<double>(kDeferredMs));
            cJSON_AddItemToObject(result, "queue", queue);
        }
        cJSON *circuit = cJSON_CreateObject();
        if (circuit) {
            cJSON_AddStringToObject(circuit, "state", "disabled");
            cJSON_AddNumberToObject(circuit, "consecutive_failures", 0);
            cJSON_AddNumberToObject(circuit, "opened", 0);
            cJSON_AddItemToObject(result, "circuit", circuit);
        }
    }
    cJSON *extension = cJSON_CreateObject();
    if (extension) {
        cJSON_AddNumberToObject(extension, "pid", static_cast<double>(getpid()));
        cJSON_AddBoolToObject(extension, "native", true);
        cJSON_AddStringToObject(extension, "backend", backend ? "attached" : "unavailable");
        cJSON_AddBoolToObject(extension, "event_replay", true);
        cJSON_AddNumberToObject(extension, "replay_capacity", static_cast<double>(kHistory));
        cJSON_AddNumberToObject(extension, "standard_methods", static_cast<double>(kMethodCount));
        cJSON_AddItemToObject(result, "platform_extension", extension);
    }
}

void ServeStatus(Exchange &x) {
    cJSON *result = cJSON_CreateObject();
    if (result) FillCommonStatus(result, x.hub, false, x.backend);
    ReplyOwned(x.c, result);
}
void ServeCapabilities(Exchange &x) {
    cJSON *result = BuildCapabilityObject(x.hub);
    ReplyOwned(x.c, result);
}
static void ServeHealth(Client &c, Hub *hub, bool head) {
    cJSON *result = cJSON_CreateObject();
    if (!result) {
        Reply(c, 500, "Internal Server Error", ERROR_BODY("internal_error", "internal error"));
        return;
    }
    FillCommonStatus(result, hub, true, nullptr);
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(result, "ok");
    const bool healthy = ok && cJSON_IsTrue(ok);
    char *text = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    if (!text) {
        Reply(c, 500, "Internal Server Error", ERROR_BODY("internal_error", "internal error"));
        return;
    }
    if (head) {
        Reply(c, healthy ? 200 : 503, healthy ? "OK" : "Service Unavailable", "");
    } else {
        Reply(c, healthy ? 200 : 503, healthy ? "OK" : "Service Unavailable", text);
    }
    free(text);
}
// WeChat's "拍一戳". Not a Satori method: an internal extra on the same account rules as the rpc
// methods (token + login headers), handled by the module's provider.
void ServePat(Exchange &x) {
    const cJSON *channel_id = cJSON_GetObjectItemCaseSensitive(x.body, "channel_id");
    const cJSON *user_id = cJSON_GetObjectItemCaseSensitive(x.body, "user_id");
    if (!ResolveLogin(x.c, x.hub, x.head)) return;
    if (!g_pat_provider) {
        Reply(x.c, 501, "Not Implemented",
              ERROR_UNSUPPORTED_BODY("backend_not_implemented", "backend not implemented"));
        return;
    }
    if (!cJSON_IsString(channel_id) || !*channel_id->valuestring || !cJSON_IsString(user_id) ||
        !*user_id->valuestring) {
        Bad(x.c);
        return;
    }
    char detail[160] = {};
    bool rejected = false;
    if (g_pat_provider(channel_id->valuestring, user_id->valuestring, &rejected, detail, sizeof(detail))) {
        Reply(x.c, 200, "OK", "{\"ok\":true}");
        return;
    }
    cJSON *failure = cJSON_CreateObject();
    if (!failure) {
        ReplyOwned(x.c, nullptr);
        return;
    }
    cJSON_AddStringToObject(failure, "contract", "satori-link/v1");
    cJSON_AddStringToObject(failure, "code", "pat_failed");
    cJSON_AddStringToObject(failure, "message", detail[0] ? detail : "pat failed");
    cJSON_AddStringToObject(failure, "category", rejected ? "temporarily_unavailable" : "platform_error");
    cJSON_AddStringToObject(failure, "retry_class", rejected ? "safe" : "never");
    cJSON_AddStringToObject(failure, "diagnostic_ref", "diag://satori-wx/pat");
    cJSON *platform = cJSON_CreateObject();
    if (platform) {
        cJSON_AddItemToObject(failure, "platform_error", platform);
        if (rejected) cJSON_AddBoolToObject(platform, "rejected", true);
    }
    char *text = cJSON_PrintUnformatted(failure);
    Reply(x.c, 502, "Request Failed", text ? text : "{}");
    free(text);
    cJSON_Delete(failure);
}
void ServeMediaInfo(Exchange &x, const cJSON *login) {
    const cJSON *uri_value = cJSON_GetObjectItemCaseSensitive(x.body, "uri");
    if (!cJSON_IsString(uri_value) || !*uri_value->valuestring) {
        Bad(x.c);
        return;
    }
    const char *uri = uri_value->valuestring;
    if (strncmp(uri, "internal:", 9)) {
        Reply(x.c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_target", "uri must be internal:"));
        return;
    }
    const char *platform = uri + 9, *slash = strchr(platform, '/');
    if (!slash || slash == platform) {
        Reply(x.c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_internal_url", "invalid internal url"));
        return;
    }
    const char *user = slash + 1, *slash2 = strchr(user, '/');
    if (!slash2 || slash2 == user || !slash2[1]) {
        Reply(x.c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_internal_url", "invalid internal url"));
        return;
    }
    char platform_buf[64], user_buf[160];
    const size_t platform_size = slash - platform, user_size = slash2 - user;
    if (platform_size >= sizeof(platform_buf) || user_size >= sizeof(user_buf)) {
        Reply(x.c, 400, "Bad Request", ERROR_INVALID_TARGET_BODY("invalid_internal_url", "invalid internal url"));
        return;
    }
    memcpy(platform_buf, platform, platform_size);
    platform_buf[platform_size] = 0;
    memcpy(user_buf, user, user_size);
    user_buf[user_size] = 0;
    const cJSON *lp = cJSON_GetObjectItemCaseSensitive(login, "platform");
    const cJSON *lu = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(login, "user"), "id");
    if (!cJSON_IsString(lp) || !cJSON_IsString(lu) || strcmp(lp->valuestring, platform_buf) ||
        strcmp(lu->valuestring, user_buf)) {
        Reply(x.c, 403, "Forbidden", ERROR_PERMISSION_BODY("login_not_found", "media belongs to another login"));
        return;
    }
    const char *path = slash2 + 1;
    cJSON *media = nullptr;
    if (!strncmp(path, "_tmp/", 5)) {
        media = MediaRefForTemp(platform_buf, user_buf, path + 5, uri);
    } else {
        MediaFile file{};
        if (g_media_resolver && g_media_resolver(user_buf, path, &file)) {
            struct stat info{};
            const int fd = open(file.path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
                const char *sha = CachedFileSha(file.path, info);
                const char *base = strrchr(file.path, '/');
                char owner[256];
                snprintf(owner, sizeof(owner), "%s:%s", platform_buf, user_buf);
                media = cJSON_CreateObject();
                if (media) {
                    const uint64_t ttl = 604800000ull;
                    cJSON_AddStringToObject(media, "uri", uri);
                    cJSON_AddStringToObject(media, "owner_login", owner);
                    cJSON_AddStringToObject(media, "mime",
                                            file.content_type[0] ? file.content_type : "application/octet-stream");
                    cJSON_AddStringToObject(media, "filename", base ? base + 1 : path);
                    cJSON_AddNumberToObject(media, "size_bytes", static_cast<double>(info.st_size));
                    if (sha && *sha) cJSON_AddStringToObject(media, "sha256", sha);
                    cJSON_AddNumberToObject(media, "max_bytes", static_cast<double>(1ull << 30));
                    cJSON_AddBoolToObject(media, "streaming", true);
                    cJSON_AddBoolToObject(media, "range", true);
                    cJSON_AddNumberToObject(media, "ttl_ms", static_cast<double>(ttl));
                    cJSON_AddNumberToObject(media, "expires_at_ms", static_cast<double>(WallMs() + ttl));
                }
            }
            if (fd >= 0) close(fd);
        }
    }
    if (!media) {
        const bool expired = !strncmp(path, "_tmp/", 5) && TempStoreRecentlyExpired(path + 5);
        Reply(x.c, 404, "Not Found",
              expired ? ERROR_INVALID_TARGET_BODY("media_expired", "media expired")
                      : ERROR_INVALID_TARGET_BODY("media_not_found", "media not found"));
        return;
    }
    ReplyOwned(x.c, media);
}

void ServeWebHook(Exchange &x, bool create) {
    const cJSON *url = cJSON_GetObjectItemCaseSensitive(x.body, "url");
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(x.body, "token");
    bool ok = cJSON_IsString(url) && *url->valuestring && (!token || cJSON_IsString(token));
    if (ok)
        ok = create ? AddWebHook(x.hooks, url->valuestring, token ? token->valuestring : "")
                    : RemoveWebHook(x.hooks, url->valuestring);
    Reply(x.c, ok ? 200 : 400, ok ? "OK" : "Bad Request",
          ok ? "{}" : ERROR_INVALID_TARGET_BODY("invalid_webhook", "invalid webhook"));
}
// A Satori method: needs the login the request names, online and serving it.
void ServeMethod(Exchange &x, const Method &rpc, const Multipart *uploads, const char *type, const char *data,
                 size_t size, bool *deferred) {
    *deferred = false;
    const cJSON *login = ResolveLogin(x.c, x.hub, x.head);
    if (!login) return;
    if (!strcmp(rpc.name, "login.get")) {
        ReplyJson(x.c, login);
        return;
    }
    if (!LoginOnline(login)) {
        Reply(x.c, 503, "Service Unavailable", ERROR_TEMP_BODY("login_offline", "login offline"));
        return;
    }
    // Internal methods are not login.features; whether they exist is the route table's business.
    if (strncmp(rpc.name, "internal/", 9) && !LoginServes(login, rpc.name)) {
        Reply(x.c, 404, "Not Found", ERROR_UNSUPPORTED_BODY("unsupported_method", "unsupported method"));
        return;
    }
    const cJSON *login_platform = cJSON_GetObjectItemCaseSensitive(login, "platform");
    const cJSON *login_user = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(login, "user"), "id");
    const char *platform = x.head.Get("Satori-Platform"), *user = x.head.Get("Satori-User-ID");
    if (!*platform && cJSON_IsString(login_platform)) platform = login_platform->valuestring;
    if (!*user && cJSON_IsString(login_user)) user = login_user->valuestring;
    if (rpc.upload) {
        Upload(x.c, platform, user, uploads);
        return;
    }
    if (!ValidateParams(rpc, x.body)) {
        Bad(x.c);
        return;
    }
    if (!strcmp(rpc.name, "internal/media.info")) {
        const cJSON *login = ResolveLogin(x.c, x.hub, x.head);
        if (!login) return;
        ServeMediaInfo(x, login);
        return;
    }
    if (!x.backend || !x.backend->call) {
        Reply(x.c, 501, "Not Implemented",
              ERROR_UNSUPPORTED_BODY("backend_not_implemented", "backend not implemented"));
        return;
    }
    // message.create is the one method that can wait seconds inside WeChat (picture/video row
    // confirmation, upload settlement). Keep it off the poll loop. Ownership of the parsed body
    // moves into the job; Rpc() then skips its cJSON_Delete.
    const char *contract_header = x.head.Get("X-Satori-Contract");
    const char *accept = x.head.Get("Accept");
    const bool contract_mode = *contract_header || (accept && strstr(accept, "application/vnd.satori-link+json"));
    const char *idem_header = x.head.Get("Idempotency-Key");
    if (!strcmp(rpc.name, "message.create")) {
        uint64_t id = 0;
        if (!RpcSubmit(x.c, x.backend, &rpc, const_cast<cJSON *>(x.body), platform, user, contract_mode, idem_header,
                       SessionId(x.hub), SessionEpoch(x.hub), Latest(x.hub), &id)) {
            Reply(x.c, 503, "Service Unavailable", ERROR_TEMP_BODY("outbound_queue_full", "outbound queue full"));
            return;
        }
        x.c.async_id = id;
        x.c.deadline = Now() + kDeferredMs;
        *deferred = true;
        return;
    }
    Request request{};
    request.method = &rpc;
    request.platform = platform;
    request.user = user;
    request.params = x.body;
    request.content_type = type;
    request.raw = data;
    request.size = size;
    request.uploads = nullptr;
    request.contract_mode = contract_mode;
    request.idempotency_key = *idem_header ? idem_header : nullptr;
    request.session_id = SessionId(x.hub);
    request.session_epoch = SessionEpoch(x.hub);
    request.sequence = Latest(x.hub);
    Response response = x.backend->call(x.backend->context, request);
    const int code = response.status >= 200 && response.status <= 599 ? response.status : 500;
    char *text = response.body ? cJSON_PrintUnformatted(response.body) : nullptr;
    Reply(x.c, code,
          code < 300    ? "OK"
          : code == 404 ? "Not Found"
          : code == 501 ? "Not Implemented"
                        : "Request Failed",
          text ? text : "{}");
    free(text);
    cJSON_Delete(response.body);
}
// The authenticated POST routes: Satori methods plus the module's own /v1/internal and /v1/meta extras.
void Rpc(Client &c, Hub *hub, const Backend *backend, WebHooks *hooks, const Head &head, size_t body_size) {
    const char *path = head.path;
    const bool meta = !strcmp(path, "/v1/meta");
    const bool status = !strcmp(path, "/v1/internal/status");
    const bool capabilities = !strcmp(path, "/v1/internal/capabilities");
    const bool webhook_create = !strcmp(path, "/v1/meta/webhook.create");
    const bool webhook_delete = !strcmp(path, "/v1/meta/webhook.delete");
    const bool pat = !strcmp(path, "/v1/internal/pat");
    const bool stealth = !strcmp(path, "/v1/internal/stealth");
    const Method *rpc = !strncmp(path, "/v1/", 4) ? FindMethod(path + 4) : nullptr;
    if (!rpc && !strncmp(path, "/v1/", 4)) rpc = FindInternalMethod(path + 4);
    if (!rpc && !strcmp(path + 4, kAtAllQuota.name)) rpc = &kAtAllQuota;
    if (!meta && !status && !capabilities && !webhook_create && !webhook_delete && !pat && !stealth && !rpc) {
        Reply(c, 404, "Not Found", ERROR_UNSUPPORTED_BODY("not_found", "unknown API route"));
        return;
    }
    if (strcmp(head.method, "POST")) {
        Reply(c, 405, "Method Not Allowed", ERROR_UNSUPPORTED_BODY("method_not_allowed", "method not allowed"));
        return;
    }
    const char *type = head.Get("Content-Type");
    const char *data = c.input + head.length;
    cJSON *body = nullptr;
    Multipart uploads{};
    if (rpc && rpc->upload) {
        if (!MultipartType(type)) {
            Reply(c, 415, "Unsupported Media Type",
                  ERROR_UNSUPPORTED_BODY("unsupported_media_type", "expected application/json"));
            return;
        }
        if (!ParseMultipart(type, data, body_size, &uploads)) {
            Bad(c);
            return;
        }
    } else {
        if (body_size && (strncasecmp(type, "application/json", 16) || (type[16] && type[16] != ';'))) {
            Reply(c, 415, "Unsupported Media Type",
                  ERROR_UNSUPPORTED_BODY("unsupported_media_type", "expected application/json"));
            return;
        }
        body = body_size ? Json(data, body_size) : cJSON_CreateObject();
        // Structural parse only here; a method's own parameter rules are checked after we
        // know the login actually supports it, so an unsupported method answers 404 (not a
        // misleading 400) whatever its parameters look like.
        if (!body) {
            Bad(c);
            return;
        }
        // The parsed tree owns its strings; the request bytes are no longer needed. Clearing
        // them also keeps an authenticated multi-megabyte message.create body from tripping the
        // generic "input buffer full" check after it has been handed to the deferred worker.
        c.used = 0;
    }
    bool deferred = false;
    Exchange x{c, hub, backend, hooks, head, body};
    if (meta)
        ReplyJson(c, Meta(hub));
    else if (status)
        ServeStatus(x);
    else if (capabilities)
        ServeCapabilities(x);
    else if (pat)
        ServePat(x);
    else if (stealth) {
        cJSON *result = cJSON_CreateObject();
        if (result) satori::StealthStatus(result);
        ReplyOwned(c, result);
    } else if (webhook_create || webhook_delete)
        ServeWebHook(x, webhook_create);
    else
        ServeMethod(x, *rpc, &uploads, type, data, body_size, &deferred);
    if (!deferred) cJSON_Delete(body);
}
// One step of a client's HTTP exchange: finish a streamed upload, or parse what has arrived and
// answer, upgrade or start streaming. Returns without doing anything until the whole request is here.
void Http(Client &c, const Config &config, Hub *hub, const Backend *backend, WebHooks *hooks) {
    if (c.upload) {
        UploadPump(c);
        return;
    }
    Head head;
    if (!ReadHead(c, &head)) return;
    if (!*head.Get("Host") || *head.Get("Transfer-Encoding")) {
        Bad(c);
        return;
    }
    const char *expect = head.Get("Expect");
    const bool wants_continue = !strcasecmp(expect, "100-continue");
    if (*expect && !wants_continue) {
        Reply(c, 417, "Expectation Failed", ERROR_INVALID_TARGET_BODY("expectation_failed", "expectation failed"));
        return;
    }
    uint64_t announced = 0;
    if (!ParseLength(c, head.Get("Content-Length"), &announced)) return;
    if (!strcmp(head.path, "/healthz")) {
        if (announced) {
            Bad(c);
            return;
        }
        if (strcmp(head.method, "GET") && strcmp(head.method, "HEAD")) {
            Reply(c, 405, "Method Not Allowed", ERROR_UNSUPPORTED_BODY("method_not_allowed", "method not allowed"),
                  "GET, HEAD");
            return;
        }
        ServeHealth(c, hub, !strcmp(head.method, "HEAD"));
        return;
    }
    const bool streamed_upload = announced > 0 && !strcmp(head.path, "/v1/upload.create");
    if (!streamed_upload && announced > kUploadMax) {
        TooLarge(c);
        return;
    }
    if (streamed_upload) {
        StartUpload(c, config, hub, head, announced, wants_continue);
        return;
    }
    const size_t body_size = static_cast<size_t>(announced);
    if (body_size > kMessage && !AdmitLargeBody(c, config, head, body_size)) return;
    if (c.used < head.length + body_size) {
        // curl and some SDKs hold the body back until the server says to go ahead.
        if (wants_continue && !c.continued) SendContinue(c);
        return;
    }
    if (!strcmp(head.path, "/v1/events")) {
        Events(c, head, body_size);
    } else if (!strncmp(head.path, "/v1/proxy/", 10)) {
        ProxyRoute(c, hub, head, body_size);
    } else if (Authorize(c, config, head.Get("Authorization"), head.query)) {
        Rpc(c, hub, backend, hooks, head, body_size);
    }
}
} // namespace

void SetStatusProvider(StatusProvider provider) { g_status_provider = provider; }
void SetPatProvider(PatProvider provider) { g_pat_provider = provider; }
void SetTempDir(const char *dir) { TempStoreSetDir(dir); }
void SetMediaResolver(MediaResolver resolver) { g_media_resolver = resolver; }

bool ReadConfig(int fd, Config *config) {
    char data[1025];
    size_t used = 0;
    for (;;) {
        const ssize_t n = read(fd, data + used, sizeof(data) - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (!n) break;
        used += n;
        if (used == sizeof(data) - 1) return false;
    }
    if (memchr(data, 0, used)) return false;
    data[used] = 0;
    Config parsed;
    bool token_seen = false, port_seen = false, send_seen = false, allow_seen = false;
    char *state = nullptr;
    for (char *line = strtok_r(data, "\n", &state); line; line = strtok_r(nullptr, "\n", &state)) {
        const size_t n = strlen(line);
        if (n && line[n - 1] == '\r') line[n - 1] = 0;
        if (!*line || *line == '#') continue;
        if (!strncmp(line, "token=", 6) && !token_seen) {
            if (!TokenValid(line + 6)) return false;
            strcpy(parsed.token, line + 6);
            token_seen = true;
        } else if (!strncmp(line, "port=", 5) && !port_seen) {
            unsigned port = 0;
            for (const char *p = line + 5; *p; ++p) {
                if (*p < '0' || *p > '9') return false;
                port = port * 10 + (*p - '0');
                if (port > 65535) return false;
            }
            if (port < 1024) return false;
            parsed.port = port;
            port_seen = true;
        } else if (!strncmp(line, "send=", 5) && !send_seen) {
            // Retired switch: the value must still be on|off (a typo stays a hard error), but it
            // changes nothing.
            const char *value = line + 5;
            if (strcmp(value, "on") && strcmp(value, "off")) return false;
            send_seen = true;
        } else if (!strncmp(line, "send_allow=", 11) && !allow_seen) {
            // Retired whitelist; accepted and ignored for the same reason.
            allow_seen = true;
        } else
            return false;
    }
    if (!token_seen) return false;
    *config = parsed;
    return true;
}
// Clears a stop left over from a previous run, before the new server thread is created.
void Begin() {
    pthread_mutex_lock(&g_stop_mu);
    g_stop_requested = false;
    pthread_mutex_unlock(&g_stop_mu);
}

void Stop() {
    pthread_mutex_lock(&g_stop_mu);
    g_stop_requested = true;
    if (g_stop_write >= 0) {
        const char byte = 1;
        const ssize_t ignored = write(g_stop_write, &byte, 1);
        (void)ignored;
    }
    pthread_mutex_unlock(&g_stop_mu);
}

int Listen(const Config &config) {
    if (!TokenValid(config.token)) {
        errno = EINVAL;
        return -1;
    }
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    const int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) || listen(fd, kClients)) {
        const int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}
void Run(int listener, const Config &config, EventBus *bus, const Backend *backend) {
    g_has_token = config.token[0] != 0;
    g_started_epoch_ms = WallMs();
    Hub *hub = CreateHub();
    WebHooks *hooks = hub ? CreateWebHooks() : nullptr;
    g_hooks = hooks;
    g_backend = backend;
    auto *clients = hooks ? static_cast<Client *>(calloc(kClients, sizeof(Client))) : nullptr;
    int stop_pipe[2];
    pthread_mutex_lock(&g_stop_mu);
    const bool started = clients && !g_stop_requested && pipe2(stop_pipe, O_CLOEXEC | O_NONBLOCK) == 0;
    if (started) {
        g_stop_read = stop_pipe[0];
        g_stop_write = stop_pipe[1];
    }
    pthread_mutex_unlock(&g_stop_mu);
    if (!started) {
        free(clients);
        if (hooks) DestroyWebHooks(hooks);
        if (hub) DestroyHub(hub);
        close(listener);
        return;
    }
    RpcDiscard();
    for (int i = 0; i < kClients; ++i) {
        clients[i].fd = -1;
        clients[i].slot = i;
        clients[i].file_fd = -1;
    }
    SetServerReady(true);
    NotifyStateChanged();
    for (;;) {
        // Results of deferred RPCs are delivered before anything else, so a 12-second WeChat
        // send can never delay a WebSocket event or another client's request.
        RpcDrain(g_rpc_fd);
        RpcCompletions(clients);
        // Drain a bounded native producer queue before polling clients.
        DrainWake(bus);
        bool meta = false;
        for (int budget = 0; budget < 32; ++budget) {
            char *event = Take(bus, &meta);
            if (!event) break;
            char *signal = Apply(hub, event, meta);
            free(event);
            if (!signal) continue;
            // Message events use per-client history cursors, preserving order and applying backpressure.
            const bool immediate = meta;
            if (immediate) {
                for (int i = 0; i < kClients; ++i) {
                    Client &c = clients[i];
                    if (c.fd >= 0 && c.identified && !c.closing) Frame(c, 1, signal, strlen(signal));
                }
            }
            // Optional WebHook delivery is best-effort and never blocks the poll loop.
            if (WebHookCount(hooks)) {
                char *body = EnvelopeBody(signal);
                if (body) {
                    PushWebHook(hooks, immediate ? 5 : 0, body);
                    free(body);
                }
            }
            free(signal);
        }
        pollfd fds[kClients + 4]{};
        fds[kClients + 1] = {BusFd(bus), POLLIN, 0};
        fds[kClients + 2] = {g_stop_read, POLLIN, 0};
        fds[kClients + 3] = {g_rpc_fd, POLLIN, 0};
        fds[0] = {listener, POLLIN, 0};
        int timeout = -1;
        for (int i = 0; i < kClients; ++i) {
            Client &c = clients[i];
            if (c.fd >= 0 && c.identified && !c.closing && Now() >= c.next_ping) {
                static const char kPing[] = "{\"op\":1,\"body\":{\"interval_ms\":20000}}";
                Frame(c, 1, kPing, sizeof(kPing) - 1);
                c.next_ping = Now() + kHeartbeatMs;
                g_ws_pings++;
            }
            if (c.fd >= 0 && Now() >= c.deadline) {
                if (c.ws && !c.closing) {
                    if (c.identified) g_ws_reaped++;
                    Close(c, c.identified ? 4008 : 4004);
                } else {
                    Drop(c);
                }
            }
            if (c.fd >= 0 && c.identified && !c.closing) {
                if (!CanDeliver(hub, c.cursor, c.replay_until))
                    Close(c, 4009);
                else
                    for (unsigned budget = 0; budget < kReplayBurst; ++budget) {
                        uint64_t next = c.cursor;
                        const char *event = NextEvent(hub, &next, c.replay_until);
                        if (!event) {
                            c.cursor = next;
                            break;
                        }
                        // Hold history back while a slow reader still has a backlog, but always let
                        // one event through so a single large message can never wedge the stream.
                        if (c.pending - c.sent > kOutputSoft) break;
                        Frame(c, 1, event, strlen(event));
                        c.cursor = next;
                        if (c.fd < 0) break;
                    }
            }
            const size_t before = c.used;
            if (c.fd >= 0 && c.ws && !c.closing && c.used) WebSocket(c, config, hub);
            if (c.fd >= 0) {
                const int64_t remaining = c.deadline - Now();
                int wait = remaining > 0 ? static_cast<int>(remaining) : 0;
                if (c.used && c.used < before) wait = 0;
                if (timeout < 0 || wait < timeout) timeout = wait;
            }
            fds[i + 1] = {c.fd,
                          static_cast<short>(((c.closing || c.async_id) ? 0 : POLLIN) |
                                             (c.pending > c.sent || c.file_left ? POLLOUT : 0)),
                          0};
        }
        const int ready = poll(fds, kClients + 4, timeout);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (fds[kClients + 2].revents & POLLIN) break;
        if (fds[kClients + 3].revents & POLLIN) {
            RpcDrain(g_rpc_fd);
            RpcCompletions(clients);
        }
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        if (fds[0].revents & POLLIN) {
            // Accept a bounded number so a connection flood cannot starve existing clients.
            for (int count = 0; count < kClients; ++count) {
                const int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (fd < 0) break;
                Client *slot = nullptr;
                for (int i = 0; i < kClients; ++i)
                    if (clients[i].fd < 0) {
                        slot = &clients[i];
                        break;
                    }
                if (!slot) {
                    close(fd);
                    continue;
                }
                memset(slot, 0, sizeof(*slot));
                slot->slot = static_cast<int>(slot - clients);
                slot->async_id = 0;
                slot->input = static_cast<char *>(malloc(kInput + 1));
                if (!slot->input) {
                    close(fd);
                    continue;
                }
                slot->input_capacity = kInput + 1;
                slot->fd = fd;
                slot->file_fd = -1;
                slot->deadline = Now() + kRequestMs;
            }
        }
        for (int i = 0; i < kClients; ++i) {
            Client &c = clients[i];
            const short events = fds[i + 1].revents;
            if (c.fd < 0 || fds[i + 1].fd != c.fd) continue;
            if (events & (POLLERR | POLLNVAL)) {
                Drop(c);
                continue;
            }
            if (!c.closing && !c.async_id && (events & POLLIN)) {
                const ssize_t n = recv(c.fd, c.input + c.used, c.input_capacity - 1 - c.used, 0);
                if (n > 0) {
                    c.used += n;
                    if (c.ws)
                        WebSocket(c, config, hub);
                    else
                        Http(c, config, hub, backend, hooks);
                    if (c.fd >= 0 && c.used == c.input_capacity - 1 && !c.closing) {
                        if (c.ws)
                            Close(c, 1009);
                        else
                            Reply(c, 413, "Content Too Large",
                                  ERROR_INVALID_TARGET_BODY("payload_too_large", "payload too large"));
                    }
                } else if (!n || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    Drop(c);
                    continue;
                }
            }
            if (c.fd >= 0 && (c.pending > c.sent || c.file_left) && (events & POLLOUT)) {
                // A streamed body is pulled from its file only once the socket has drained.
                if (c.pending == c.sent && c.file_left && !FillFromFile(c)) {
                    Drop(c);
                    continue;
                }
                if (c.pending > c.sent) {
                    const ssize_t n = send(c.fd, c.output + c.sent, c.pending - c.sent, MSG_NOSIGNAL);
                    if (n > 0) {
                        c.sent += n;
                        if (c.file_left) c.deadline = Now() + kStreamMs;
                    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        Drop(c);
                        continue;
                    }
                }
                if (c.sent == c.pending && !c.file_left) {
                    c.sent = c.pending = 0;
                    if (c.closing) Drop(c);
                }
            }
            if (c.fd >= 0 && (events & POLLHUP) && !(events & POLLIN)) Drop(c);
        }
    }
    for (int i = 0; i < kClients; ++i) Drop(clients[i]);
    RpcCancelQueued();
    RpcDiscard();
    free(clients);
    DestroyHub(hub);
    DestroyWebHooks(hooks);
    close(listener);
    pthread_mutex_lock(&g_stop_mu);
    if (g_stop_read >= 0) close(g_stop_read);
    if (g_stop_write >= 0) close(g_stop_write);
    g_stop_read = g_stop_write = -1;
    pthread_mutex_unlock(&g_stop_mu);
    SetServerReady(false);
    g_hooks = nullptr;
    g_backend = nullptr;
    NotifyStateChanged();
}
} // namespace satori
