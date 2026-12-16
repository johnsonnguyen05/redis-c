#include "server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

#include "log.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS: SO_NOSIGPIPE is set per socket instead
#endif

namespace {

constexpr size_t kReadChunk = 64 * 1024;
constexpr size_t kMaxQueryBuffer = 1024ULL * 1024 * 1024;       // 1 GB of unparsed input
constexpr size_t kMaxOutputBuffer = 512ULL * 1024 * 1024;       // client not reading replies
constexpr size_t kShrinkThreshold = 1024 * 1024;                // free big idle buffers
constexpr int kCronIntervalMs = 100;
constexpr int64_t kActiveExpireBudgetUs = 25000;                // 25% of a cron tick

int64_t mono_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
           fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

void configure_client_socket(int fd) {
    int one = 1;
    // Replies are small and latency-sensitive: don't let Nagle hold them back.
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    // Detect peers that vanished without closing the connection.
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    // Writing to a closed socket must return EPIPE, not kill the process.
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

std::string peer_name(const sockaddr_storage& ss) {
    char host[INET6_ADDRSTRLEN] = "?";
    int port = 0;
    if (ss.ss_family == AF_INET) {
        auto* a = reinterpret_cast<const sockaddr_in*>(&ss);
        inet_ntop(AF_INET, &a->sin_addr, host, sizeof(host));
        port = ntohs(a->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        auto* a = reinterpret_cast<const sockaddr_in6*>(&ss);
        inet_ntop(AF_INET6, &a->sin6_addr, host, sizeof(host));
        port = ntohs(a->sin6_port);
    }
    return std::string(host) + ":" + std::to_string(port);
}

void release_if_large(std::string& s) {
    if (s.empty() && s.capacity() > kShrinkThreshold) std::string().swap(s);
}

}  // namespace

Server::Server(ServerConfig cfg) : cfg_(std::move(cfg)) {}

Server::~Server() {
    for (auto& [fd, c] : clients_) ::close(fd);
    if (listen_fd_ >= 0) ::close(listen_fd_);
}

bool Server::start(std::string& err) {
    start_ms_ = now_ms();

    if (cfg_.appendonly) {
        aof_ = std::make_unique<Aof>(cfg_.aof_file, cfg_.fsync, cfg_.aof_rewrite_min_size);
        auto t0 = mono_ms();
        size_t loaded = 0;
        db_.set_loading(true);
        bool ok = aof_->load(
            [this](const std::vector<std::string>& argv) {
                std::string sink;  // replies are discarded during replay
                CommandContext ctx{db_, argv, sink, nullptr};
                return execute(ctx) != nullptr;
            },
            loaded, err);
        db_.set_loading(false);
        if (!ok) return false;
        if (loaded > 0) {
            log_info("AOF loaded: %zu commands, %zu keys in %lld ms", loaded, db_.size(),
                     static_cast<long long>(mono_ms() - t0));
        }
        if (!aof_->open(err)) return false;
    }

    return listen_socket(err);
}

bool Server::listen_socket(std::string& err) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* res = nullptr;
    std::string port_str = std::to_string(cfg_.port);
    int rc = getaddrinfo(cfg_.bind.c_str(), port_str.c_str(), &hints, &res);
    if (rc != 0) {
        err = "cannot resolve bind address " + cfg_.bind + ": " + gai_strerror(rc);
        return false;
    }

    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        // Allow an immediate restart while old connections sit in TIME_WAIT.
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 511) == 0 &&
            set_nonblocking(fd)) {
            listen_fd_ = fd;
            break;
        }
        err = std::string("cannot listen on ") + cfg_.bind + ":" + port_str + ": " + std::strerror(errno);
        ::close(fd);
    }
    freeaddrinfo(res);
    if (listen_fd_ < 0) {
        if (err.empty()) err = "cannot create listening socket";
        return false;
    }

    // With --port 0 the kernel picks a free port; report the real one.
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&ss), &len);
    port_ = ss.ss_family == AF_INET6 ? ntohs(reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port)
                                     : ntohs(reinterpret_cast<sockaddr_in*>(&ss)->sin_port);

    if (!loop_.set_interest(listen_fd_, kEventRead)) {
        err = "cannot register listening socket";
        return false;
    }
    return true;
}

void Server::run(const volatile std::sig_atomic_t& stop) {
    log_info("Ready to accept connections on %s:%d (%s)", cfg_.bind.c_str(), port_,
             EventLoop::backend_name());

    std::vector<FiredEvent> fired;
    int64_t next_cron = mono_ms() + kCronIntervalMs;

    while (!stop) {
        before_sleep();

        int timeout = static_cast<int>(std::max<int64_t>(0, next_cron - mono_ms()));
        if (loop_.poll(timeout, fired) < 0) {
            log_error("event loop poll failed: %s", std::strerror(errno));
            break;
        }

        for (const auto& ev : fired) {
            if (ev.fd == listen_fd_) {
                accept_clients();
                continue;
            }
            // Look the client up for each event: an earlier event in this
            // batch may have closed it.
            auto it = clients_.find(ev.fd);
            if (it == clients_.end()) continue;
            if (ev.mask & kEventRead) {
                handle_readable(*it->second);
                it = clients_.find(ev.fd);
                if (it == clients_.end()) continue;
            }
            if (ev.mask & kEventWrite) flush_output(*it->second);
        }

        if (mono_ms() >= next_cron) {
            cron();
            next_cron = mono_ms() + kCronIntervalMs;
        }
    }

    log_info("Shutting down: flushing replies and the AOF");
    before_sleep();
    if (aof_) aof_->shutdown();
}

void Server::accept_clients() {
    // Level-triggered: accept a bounded batch, the rest wait for the next round.
    for (int i = 0; i < 1000; i++) {
        sockaddr_storage ss{};
        socklen_t len = sizeof(ss);
        int fd = accept(listen_fd_, reinterpret_cast<sockaddr*>(&ss), &len);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                log_warn("accept failed: %s", std::strerror(errno));
            }
            return;
        }
        if (!set_nonblocking(fd)) {
            ::close(fd);
            continue;
        }
        configure_client_socket(fd);

        if (clients_.size() >= cfg_.maxclients) {
            static const char kMsg[] = "-ERR max number of clients reached\r\n";
            (void)!send(fd, kMsg, sizeof(kMsg) - 1, MSG_NOSIGNAL);
            ::close(fd);
            stat_rejected_++;
            continue;
        }
        if (!loop_.set_interest(fd, kEventRead)) {
            ::close(fd);
            continue;
        }
        auto c = std::make_unique<Client>();
        c->fd = fd;
        c->addr = peer_name(ss);
        clients_.emplace(fd, std::move(c));
        stat_connections_++;
    }
}

void Server::handle_readable(Client& c) {
    static char chunk[kReadChunk];
    ssize_t n = recv(c.fd, chunk, sizeof(chunk), 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
        close_client(c.fd);
        return;
    }
    if (n == 0) {  // orderly shutdown by the peer
        close_client(c.fd);
        return;
    }
    if (c.close_after_write) return;  // ignore input after QUIT / protocol error

    c.inbuf.append(chunk, static_cast<size_t>(n));
    if (c.inbuf.size() - c.inpos > kMaxQueryBuffer) {
        log_warn("closing client %s: query buffer exceeded %zu bytes", c.addr.c_str(),
                 kMaxQueryBuffer);
        close_client(c.fd);
        return;
    }
    process_input(c);
}

void Server::process_input(Client& c) {
    // Execute every complete command in the buffer: this is what makes
    // pipelining work. Replies accumulate in outbuf and go out in one write.
    while (c.inpos < c.inbuf.size() && !c.close_after_write) {
        size_t consumed = 0;
        auto status = c.parser.parse(c.inbuf.data() + c.inpos, c.inbuf.size() - c.inpos, consumed,
                                     c.argv);
        c.inpos += consumed;
        if (status == resp::RequestParser::Status::Incomplete) break;
        if (status == resp::RequestParser::Status::Error) {
            resp::error(c.outbuf, "ERR " + c.parser.error());
            c.close_after_write = true;
            break;
        }
        if (!c.argv.empty()) execute_command(c);
    }

    // Drop consumed bytes. Erasing from the front is O(n), so only do it
    // when the consumed prefix is a large part of the buffer.
    if (c.inpos == c.inbuf.size()) {
        c.inbuf.clear();
        c.inpos = 0;
        release_if_large(c.inbuf);
    } else if (c.inpos > 0 && c.inpos >= c.inbuf.size() / 2) {
        c.inbuf.erase(0, c.inpos);
        c.inpos = 0;
    }

    if (!c.outbuf.empty() && !c.write_queued) {
        c.write_queued = true;
        pending_writes_.push_back(c.fd);
    }
}

void Server::execute_command(Client& c) {
    CommandContext ctx{db_, c.argv, c.outbuf, this};
    const Command* cmd = execute(ctx);
    stat_commands_++;

    // Only writes that actually changed something are persisted, and only
    // after they succeeded.
    if (aof_ && cmd && (cmd->flags & kCmdWrite) && ctx.dirty > 0) {
        if (ctx.propagate.empty()) {
            aof_->append(c.argv);
        } else {
            for (const auto& argv : ctx.propagate) aof_->append(argv);
        }
    }
    if (ctx.close_after_reply) c.close_after_write = true;
}

bool Server::flush_output(Client& c) {
    while (c.outpos < c.outbuf.size()) {
        ssize_t n = send(c.fd, c.outbuf.data() + c.outpos, c.outbuf.size() - c.outpos, MSG_NOSIGNAL);
        if (n > 0) {
            c.outpos += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;  // kernel send buffer full: resume when writable
        } else {
            close_client(c.fd);  // EPIPE / ECONNRESET: peer is gone
            return false;
        }
    }

    if (c.outpos == c.outbuf.size()) {
        c.outbuf.clear();
        c.outpos = 0;
        release_if_large(c.outbuf);
        if (c.close_after_write) {
            close_client(c.fd);
            return false;
        }
        loop_.set_interest(c.fd, kEventRead);
        return true;
    }

    // Partial write: ask to be told when the socket drains.
    if (c.outbuf.size() - c.outpos > kMaxOutputBuffer) {
        log_warn("closing client %s: output buffer exceeded %zu bytes", c.addr.c_str(),
                 kMaxOutputBuffer);
        close_client(c.fd);
        return false;
    }
    if (c.outpos >= c.outbuf.size() / 2) {
        c.outbuf.erase(0, c.outpos);
        c.outpos = 0;
    }
    loop_.set_interest(c.fd, kEventRead | kEventWrite);
    return true;
}

void Server::close_client(int fd) {
    loop_.set_interest(fd, kEventNone);
    ::close(fd);
    clients_.erase(fd);
}

void Server::before_sleep() {
    // AOF first: a reply must never reach a client before its write is in
    // the log (and on disk, with appendfsync always).
    if (aof_) aof_->flush();

    std::vector<int> pending;
    pending.swap(pending_writes_);
    for (int fd : pending) {
        auto it = clients_.find(fd);
        if (it == clients_.end()) continue;
        it->second->write_queued = false;
        flush_output(*it->second);
    }
}

void Server::cron() {
    stat_expired_ += db_.active_expire_cycle(kActiveExpireBudgetUs);
    if (aof_) aof_->cron(db_);
}

// ---------------------------------------------------------------------------
// ServerApi

std::string Server::info() {
    std::string s;
    auto line = [&s](const std::string& k, const std::string& v) { s += k + ":" + v + "\r\n"; };
    s += "# Server\r\n";
    line("redis_c_version", "2.0.0");
    line("multiplexing_api", EventLoop::backend_name());
    line("process_id", std::to_string(getpid()));
    line("tcp_port", std::to_string(port_));
    line("uptime_in_seconds", std::to_string((now_ms() - start_ms_) / 1000));
    s += "\r\n# Clients\r\n";
    line("connected_clients", std::to_string(clients_.size()));
    line("maxclients", std::to_string(cfg_.maxclients));
    s += "\r\n# Persistence\r\n";
    line("aof_enabled", aof_ ? "1" : "0");
    if (aof_) {
        line("aof_rewrite_in_progress", aof_->rewrite_in_progress() ? "1" : "0");
        line("aof_current_size", std::to_string(aof_->current_size()));
        line("aof_base_size", std::to_string(aof_->base_size()));
        line("aof_fsync", aof_->policy_name());
    }
    s += "\r\n# Stats\r\n";
    line("total_connections_received", std::to_string(stat_connections_));
    line("total_commands_processed", std::to_string(stat_commands_));
    line("rejected_connections", std::to_string(stat_rejected_));
    line("expired_keys", std::to_string(stat_expired_));
    s += "\r\n# Keyspace\r\n";
    if (db_.size() > 0) {
        line("db0", "keys=" + std::to_string(db_.size()) +
                        ",expires=" + std::to_string(db_.expires_size()));
    }
    return s;
}

bool Server::bgrewriteaof(std::string& err) {
    if (!aof_) {
        err = "ERR AOF is disabled";
        return false;
    }
    return aof_->start_rewrite(db_, err);
}

std::vector<std::pair<std::string, std::string>> Server::config() {
    return {
        {"bind", cfg_.bind},
        {"port", std::to_string(port_)},
        {"appendonly", aof_ ? "yes" : "no"},
        {"appendfsync", aof_ ? aof_->policy_name() : "everysec"},
        {"appendfilename", cfg_.aof_file},
        {"maxclients", std::to_string(cfg_.maxclients)},
        {"save", ""},
        {"databases", "1"},
        {"timeout", "0"},
    };
}
