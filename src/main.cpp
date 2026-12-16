#include <sys/resource.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "log.h"
#include "server.h"

namespace {

volatile std::sig_atomic_t g_stop = 0;

void on_signal(int) { g_stop = 1; }

void usage(const char* prog) {
    std::printf(
        "Usage: %s [options]\n"
        "  --port N                    TCP port (default 6379, 0 = pick a free port)\n"
        "  --bind ADDR                 address to listen on (default 127.0.0.1)\n"
        "  --dir PATH                  working directory for the AOF\n"
        "  --appendonly yes|no         enable AOF persistence (default yes)\n"
        "  --appendfilename NAME       AOF file name (default appendonly.aof)\n"
        "  --appendfsync always|everysec|no   fsync policy (default everysec)\n"
        "  --aof-rewrite-min-size SIZE auto-rewrite threshold, e.g. 64mb (default 64mb)\n"
        "  --maxclients N              max simultaneous clients (default 10000)\n"
        "  -h, --help                  show this help\n",
        prog);
}

bool parse_size(const std::string& s, size_t& out) {
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (end == s.c_str()) return false;
    std::string unit(end);
    for (auto& ch : unit) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (unit == "k" || unit == "kb") v <<= 10;
    else if (unit == "m" || unit == "mb") v <<= 20;
    else if (unit == "g" || unit == "gb") v <<= 30;
    else if (!unit.empty()) return false;
    out = static_cast<size_t>(v);
    return true;
}

bool parse_args(int argc, char** argv, ServerConfig& cfg, std::string& dir) {
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            usage(argv[0]);
            std::exit(0);
        }
        if (i + 1 >= argc) {
            std::fprintf(stderr, "missing value for %s\n", arg.c_str());
            return false;
        }
        std::string val = argv[++i];
        if (arg == "--port") {
            char* end;
            long p = std::strtol(val.c_str(), &end, 10);
            if (*end || p < 0 || p > 65535) return false;
            cfg.port = static_cast<int>(p);
        } else if (arg == "--bind") {
            cfg.bind = val;
        } else if (arg == "--dir") {
            dir = val;
        } else if (arg == "--appendonly") {
            if (val != "yes" && val != "no") return false;
            cfg.appendonly = val == "yes";
        } else if (arg == "--appendfilename") {
            cfg.aof_file = val;
        } else if (arg == "--appendfsync") {
            if (val == "always") cfg.fsync = FsyncPolicy::Always;
            else if (val == "everysec") cfg.fsync = FsyncPolicy::EverySec;
            else if (val == "no") cfg.fsync = FsyncPolicy::No;
            else return false;
        } else if (arg == "--aof-rewrite-min-size") {
            if (!parse_size(val, cfg.aof_rewrite_min_size)) return false;
        } else if (arg == "--maxclients") {
            size_t n;
            if (!parse_size(val, n) || n == 0) return false;
            cfg.maxclients = n;
        } else {
            std::fprintf(stderr, "unknown option %s\n", arg.c_str());
            return false;
        }
    }
    return true;
}

// Each client is a file descriptor: raise the soft fd limit so maxclients is
// reachable, or lower maxclients to what the OS allows.
void adjust_fd_limit(ServerConfig& cfg) {
    constexpr rlim_t kReserved = 32;  // listen socket, AOF, event loop, stdio...
    rlimit rl{};
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return;
    rlim_t want = static_cast<rlim_t>(cfg.maxclients) + kReserved;
    if (rl.rlim_cur >= want) return;

    rlim_t target = want;
    if (rl.rlim_max != RLIM_INFINITY && target > rl.rlim_max) target = rl.rlim_max;
    while (target > rl.rlim_cur) {
        rlimit attempt = rl;
        attempt.rlim_cur = target;
        if (setrlimit(RLIMIT_NOFILE, &attempt) == 0) {
            rl.rlim_cur = target;
            break;
        }
        target -= target > 256 ? 256 : 1;  // e.g. macOS caps below rlim_max
    }
    if (rl.rlim_cur < want) {
        size_t allowed = rl.rlim_cur > kReserved ? rl.rlim_cur - kReserved : 1;
        log_warn("file descriptor limit is %llu; lowering maxclients from %zu to %zu",
                 static_cast<unsigned long long>(rl.rlim_cur), cfg.maxclients, allowed);
        cfg.maxclients = allowed;
    }
}

}  // namespace

int main(int argc, char** argv) {
    ServerConfig cfg;
    std::string dir;
    if (!parse_args(argc, argv, cfg, dir)) {
        usage(argv[0]);
        return 2;
    }
    if (!dir.empty() && chdir(dir.c_str()) != 0) {
        log_error("cannot chdir to %s: %s", dir.c_str(), std::strerror(errno));
        return 1;
    }

    // A client that disconnects while we write to it must not kill us.
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART: let kevent/epoll_wait return EINTR promptly
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    adjust_fd_limit(cfg);

    Server server(cfg);
    std::string err;
    if (!server.start(err)) {
        log_error("%s", err.c_str());
        return 1;
    }
    server.run(g_stop);
    log_info("Bye");
    return 0;
}
