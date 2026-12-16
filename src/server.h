// The network server: a single-threaded, non-blocking reactor.
//
//   loop:
//     before_sleep()   flush the AOF buffer, then write pending replies
//     poll()           wait for readable / writable sockets (or the next tick)
//     dispatch         accept new clients, read + execute pipelined commands,
//                      continue partially written replies
//     cron()           every 100 ms: active expiry, AOF fsync / rewrite
//
// One thread owns all the state, so no command ever needs a lock and each
// command is atomic with respect to all others, the same model Redis uses.
#pragma once

#include <csignal>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "aof.h"
#include "commands.h"
#include "db.h"
#include "event_loop.h"
#include "resp.h"

struct ServerConfig {
    std::string bind = "127.0.0.1";
    int port = 6379;
    bool appendonly = true;
    std::string aof_file = "appendonly.aof";
    FsyncPolicy fsync = FsyncPolicy::EverySec;
    size_t aof_rewrite_min_size = 64ULL * 1024 * 1024;
    size_t maxclients = 10000;
};

class Server : public ServerApi {
public:
    explicit Server(ServerConfig cfg);
    ~Server() override;

    // Load the AOF and start listening.
    bool start(std::string& err);
    // Serve until `stop` becomes non-zero (set from a signal handler).
    void run(const volatile std::sig_atomic_t& stop);

    int port() const { return port_; }

    // ServerApi
    std::string info() override;
    bool bgrewriteaof(std::string& err) override;
    std::vector<std::pair<std::string, std::string>> config() override;

private:
    struct Client {
        int fd = -1;
        std::string addr;
        std::string inbuf;    // bytes received but not yet parsed
        size_t inpos = 0;     // parse offset into inbuf
        std::string outbuf;   // encoded replies not yet sent
        size_t outpos = 0;    // send offset into outbuf
        resp::RequestParser parser;
        std::vector<std::string> argv;
        bool close_after_write = false;  // QUIT or protocol error
        bool write_queued = false;       // already in pending_writes_
    };

    bool listen_socket(std::string& err);
    void accept_clients();
    void handle_readable(Client& c);
    void process_input(Client& c);
    void execute_command(Client& c);
    bool flush_output(Client& c);  // false if the client was closed
    void close_client(int fd);
    void before_sleep();
    void cron();

    ServerConfig cfg_;
    EventLoop loop_;
    Db db_;
    std::unique_ptr<Aof> aof_;
    int listen_fd_ = -1;
    int port_ = 0;

    std::unordered_map<int, std::unique_ptr<Client>> clients_;
    std::vector<int> pending_writes_;  // clients with replies queued this iteration

    int64_t start_ms_ = 0;
    uint64_t stat_connections_ = 0;
    uint64_t stat_rejected_ = 0;
    uint64_t stat_commands_ = 0;
    uint64_t stat_expired_ = 0;
};
