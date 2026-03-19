#include <sys/socket.h>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <iostream>
#include <unistd.h>
#include <streambuf>
#include <algorithm>
#include <thread>
#include <mutex>
#include "resp.h"
#include "handler.h"
#include "aof.h"

static std::mutex aof_mutex;

// Wraps a raw socket fd as a std::streambuf
// so it works with std::istream and std::ostream
struct SocketBuf : std::streambuf {
    int fd;
    static constexpr std::size_t RBUF_SIZE = 16 * 1024;
    char rbuf[RBUF_SIZE];

    explicit SocketBuf(int fd) : fd(fd) {
        setg(rbuf, rbuf, rbuf);
    }

    // Called by istream when it needs more data
    int underflow() override {
        ssize_t n = recv(fd, rbuf, sizeof(rbuf), 0);
        if (n <= 0) return EOF;
        setg(rbuf, rbuf, rbuf + n);
        return (unsigned char)rbuf[0];
    }

    // Called by ostream when writing bytes
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        std::streamsize total = 0;
        while (total < n) {
            ssize_t sent = send(fd, s + total, static_cast<size_t>(n - total), 0);
            if (sent <= 0) {
                return total;
            }
            total += sent;
        }
        return total;
    }

    int overflow(int c) override {
        if (c == EOF) return EOF;
        char ch = c;
        return send(fd, &ch, 1, 0) == 1 ? c : EOF;
    }

    int sync() override {
        // For socket-based streambuf, sync doesn't need to do anything
        // since send() writes directly to the socket
        return 0;
    }
};

// Global AOF instance for all connections
static Aof* global_aof = nullptr;

void handle_client(int conn_fd) {
    int nodelay = 1;
    setsockopt(conn_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    SocketBuf sockbuf(conn_fd);
    std::istream in(&sockbuf);
    std::ostream out(&sockbuf);

    Reader reader(in);
    Writer writer(out);

    while (true) {
        try {
            Value value = reader.read();

            if (value.typ != "array") {
                std::cerr << "Invalid request, expected array" << std::endl;
                continue;
            }

            if (value.array.empty()) {
                std::cerr << "Invalid request, expected array length > 0" << std::endl;
                continue;
            }

            // Extract command (uppercase) and args
            std::string command = value.array[0].bulk;
            std::transform(command.begin(), command.end(), command.begin(), ::toupper);
            std::vector<Value> args(
                std::make_move_iterator(value.array.begin() + 1),
                std::make_move_iterator(value.array.end())
            );

            // Only persist write commands
            if (command == "SET" || command == "HSET") {
                std::lock_guard<std::mutex> lock(aof_mutex);
                global_aof->write(value);
            }

            // Look up and call the handler
            auto it = Handlers.find(command);
            if (it == Handlers.end()) {
                std::cerr << "Invalid command: " << command << std::endl;
                writer.write(Value{"error", "ERR unknown command", 0, "", {}});
                continue;
            }

            Value result = it->second(args);
            writer.write(result);

        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << std::endl;
            break;
        }
    }

    close(conn_fd);
}

int main(int argc, char *argv[]) {
    std::ios::sync_with_stdio(false);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        std::cerr << strerror(errno) << std::endl;
        return 1;
    }

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        std::cerr << strerror(errno) << std::endl;
        return 1;
    }

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0) {
        std::cerr << strerror(errno) << std::endl;
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(6379);

    if (bind(server_fd, (sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << strerror(errno) << std::endl;
        return 1;
    }

    if (listen(server_fd, SOMAXCONN) < 0) {
        std::cerr << strerror(errno) << std::endl;
        return 1;
    }

    std::cout << "Listening on port: 6379" << std::endl;

    // Open AOF file and replay any previously saved commands into memory
    Aof aof("database.aof");
    global_aof = &aof;  // Set global AOF pointer for all threads

    aof.read([](Value value) {
        if (value.typ != "array" || value.array.empty()) return;

        std::string command = value.array[0].bulk;
        std::transform(command.begin(), command.end(), command.begin(), ::toupper);
        std::vector<Value> args(value.array.begin() + 1, value.array.end());

        auto it = Handlers.find(command);
        if (it != Handlers.end()) {
            it->second(args); // replay into memory, no response needed
        }
    });

    std::cout << "AOF loaded." << std::endl;

    // Accept connections in a loop and spawn a thread for each
    while (true) {
        sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);
        int conn_fd = accept(server_fd, (sockaddr*)&client_addr, &client_len);
        if (conn_fd < 0) {
            std::cerr << strerror(errno) << std::endl;
            continue;
        }

        // Spawn a new thread to handle this client
        std::thread client_thread(handle_client, conn_fd);
        client_thread.detach();  // Detach the thread so it runs independently
    }

    close(server_fd);
    return 0;
}