#include "protocol.h"
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

namespace {
struct RunArgs {
    int listener;
    satori::Config config;
};

void *Run(void *ptr) {
    const auto &args = *static_cast<const RunArgs *>(ptr);
    satori::Run(args.listener, args.config);
    return nullptr;
}

bool Closed(int fd) { return fcntl(fd, F_GETFD) == -1 && errno == EBADF; }
} // namespace

int main() {
    RunArgs args{};
    args.config.port = 0; // an ephemeral loopback port, isolated from any installed module
    memset(args.config.token, 'a', 64);
    satori::Begin();
    args.listener = satori::Listen(args.config);
    if (args.listener < 0) return 1;
    satori::Stop();
    Run(&args);
    if (satori::ServerReady() || !Closed(args.listener)) return 1;

    for (int round = 0; round < 2; ++round) {
        satori::Begin();
        args.listener = satori::Listen(args.config);
        if (args.listener < 0) return 1;
        pthread_t thread;
        if (pthread_create(&thread, nullptr, Run, &args)) return 1;
        for (int i = 0; i < 200 && !satori::ServerReady(); ++i) usleep(10000);
        const bool started = satori::ServerReady();
        satori::Stop();
        if (pthread_join(thread, nullptr) || !started || satori::ServerReady() || !Closed(args.listener)) return 1;
    }
    puts("server lifecycle tests: PASS");
}
