#include "aof.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "log.h"
#include "resp.h"

namespace {

// Write all of `len` bytes, retrying on short writes and EINTR.
bool write_all(int fd, const char* data, size_t len) {
    while (len > 0) {
        ssize_t n = ::write(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool read_file(const std::string& path, std::string& out, bool& missing) {
    missing = false;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        missing = errno == ENOENT;
        return missing;
    }
    char chunk[64 * 1024];
    while (true) {
        ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        out.append(chunk, static_cast<size_t>(n));
    }
    ::close(fd);
    return true;
}

// Emit the minimal commands that rebuild the live dataset. Large collections
// are split into commands of at most kItemsPerCmd elements.
bool write_snapshot(const Db& db, const std::string& path) {
    constexpr size_t kItemsPerCmd = 64;
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;

    std::string out;
    bool ok = true;
    auto maybe_flush = [&] {
        if (out.size() >= 64 * 1024) {
            ok = ok && write_all(fd, out.data(), out.size());
            out.clear();
        }
    };
    std::vector<std::string> cmd;
    auto emit = [&] {
        resp::command(out, cmd);
        maybe_flush();
    };

    db.for_each([&](const std::string& key, const Object& obj, int64_t expire) {
        if (auto* s = std::get_if<std::string>(&obj)) {
            cmd = {"SET", key, *s};
            emit();
        } else {
            // Collections: one variadic command per batch of elements.
            auto batched = [&](const char* name, const auto& container, auto add_item) {
                cmd = {name, key};
                size_t items = 0;
                for (const auto& item : container) {
                    add_item(item);
                    if (++items == kItemsPerCmd) {
                        emit();
                        cmd = {name, key};
                        items = 0;
                    }
                }
                if (items > 0) emit();
            };
            if (auto* l = std::get_if<List>(&obj)) {
                batched("RPUSH", *l, [&](const std::string& v) { cmd.push_back(v); });
            } else if (auto* st = std::get_if<Set>(&obj)) {
                batched("SADD", *st, [&](const std::string& v) { cmd.push_back(v); });
            } else if (auto* h = std::get_if<Hash>(&obj)) {
                batched("HSET", *h, [&](const std::pair<const std::string, std::string>& kv) {
                    cmd.push_back(kv.first);
                    cmd.push_back(kv.second);
                });
            } else if (auto* z = std::get_if<ZSet>(&obj)) {
                batched("ZADD", z->dict, [&](const std::pair<const std::string, double>& kv) {
                    cmd.push_back(resp::format_double(kv.second));
                    cmd.push_back(kv.first);
                });
            }
        }
        if (expire != -1) {
            cmd = {"PEXPIREAT", key, std::to_string(expire)};
            emit();
        }
    });

    ok = ok && write_all(fd, out.data(), out.size());
    ok = ok && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    return ok;
}

}  // namespace

Aof::Aof(std::string path, FsyncPolicy policy, size_t rewrite_min_size)
    : path_(std::move(path)), policy_(policy), rewrite_min_size_(rewrite_min_size) {}

Aof::~Aof() { shutdown(); }

const char* Aof::policy_name() const {
    switch (policy_) {
        case FsyncPolicy::Always: return "always";
        case FsyncPolicy::EverySec: return "everysec";
        case FsyncPolicy::No: return "no";
    }
    return "?";
}

bool Aof::load(const std::function<bool(const std::vector<std::string>&)>& apply,
               size_t& commands_loaded, std::string& err) {
    commands_loaded = 0;
    std::string data;
    bool missing;
    if (!read_file(path_, data, missing)) {
        err = "cannot read " + path_ + ": " + std::strerror(errno);
        return false;
    }
    if (missing) return true;

    resp::RequestParser parser;
    std::vector<std::string> argv;
    size_t pos = 0;
    while (pos < data.size()) {
        if (data[pos] != '*') {
            err = "bad file format reading the append only file at offset " + std::to_string(pos);
            return false;
        }
        size_t consumed;
        auto status = parser.parse(data.data() + pos, data.size() - pos, consumed, argv);
        if (status == resp::RequestParser::Status::Incomplete) {
            // Crash in the middle of a write: drop the partial tail so later
            // appends don't land after garbage.
            log_warn("AOF ends with a truncated command; truncating %zu bytes at offset %zu",
                     data.size() - pos, pos);
            if (::truncate(path_.c_str(), static_cast<off_t>(pos)) != 0) {
                err = std::string("cannot truncate AOF: ") + std::strerror(errno);
                return false;
            }
            data.resize(pos);
            break;
        }
        if (status == resp::RequestParser::Status::Error) {
            err = parser.error() + " (AOF offset " + std::to_string(pos) + ")";
            return false;
        }
        if (!argv.empty() && !apply(argv)) {
            err = "invalid command '" + argv[0] + "' in AOF at offset " + std::to_string(pos);
            return false;
        }
        pos += consumed;
        commands_loaded++;
    }
    current_size_ = base_size_ = data.size();
    return true;
}

bool Aof::open(std::string& err) {
    fd_ = ::open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (fd_ < 0) {
        err = "cannot open " + path_ + ": " + std::strerror(errno);
        return false;
    }
    struct stat st;
    if (fstat(fd_, &st) == 0) current_size_ = static_cast<size_t>(st.st_size);
    if (base_size_ == 0) base_size_ = current_size_;
    last_fsync_ms_ = now_ms();
    return true;
}

void Aof::append(const std::vector<std::string>& argv) {
    size_t before = buf_.size();
    resp::command(buf_, argv);
    current_size_ += buf_.size() - before;
    if (child_ > 0) rewrite_buf_.append(buf_, before, std::string::npos);
}

void Aof::flush() {
    if (fd_ < 0 || buf_.empty()) return;
    if (!write_all(fd_, buf_.data(), buf_.size())) {
        // Keep the buffer and try again next tick (e.g. disk full).
        log_error("AOF write failed: %s", std::strerror(errno));
        return;
    }
    buf_.clear();
    unsynced_ = true;
    if (policy_ == FsyncPolicy::Always) fsync_now();
}

void Aof::fsync_now() {
    if (fd_ < 0 || !unsynced_) return;
#ifdef __APPLE__
    // On macOS fsync() only reaches the drive's cache; F_FULLFSYNC is the
    // durable variant but is very slow, so use it only for "always".
    if (policy_ == FsyncPolicy::Always && fcntl(fd_, F_FULLFSYNC) == 0) {
        unsynced_ = false;
        last_fsync_ms_ = now_ms();
        return;
    }
#endif
    if (::fsync(fd_) != 0) log_error("AOF fsync failed: %s", std::strerror(errno));
    unsynced_ = false;
    last_fsync_ms_ = now_ms();
}

void Aof::cron(const Db& db) {
    if (policy_ == FsyncPolicy::EverySec && unsynced_ && now_ms() - last_fsync_ms_ >= 1000) {
        fsync_now();
    }

    if (child_ > 0) {
        int status;
        pid_t r = waitpid(child_, &status, WNOHANG);
        if (r == child_) {
            finish_rewrite(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        } else if (r < 0) {
            finish_rewrite(false);
        }
        return;
    }

    // Automatic compaction once the log has doubled since the last rewrite.
    if (current_size_ >= rewrite_min_size_ && current_size_ >= 2 * base_size_ &&
        now_ms() - rewrite_failed_ms_ > 5000) {
        std::string err;
        log_info("AOF grew from %zu to %zu bytes; starting automatic rewrite", base_size_,
                 current_size_);
        if (!start_rewrite(db, err)) log_error("cannot start AOF rewrite: %s", err.c_str());
    }
}

bool Aof::start_rewrite(const Db& db, std::string& err) {
    if (fd_ < 0) {
        err = "ERR AOF is disabled";
        return false;
    }
    if (child_ > 0) {
        err = "ERR Background append only file rewriting already in progress";
        return false;
    }
    // Make sure everything logged so far is in the file before forking.
    flush();

    std::string temp = "temp-rewriteaof-" + std::to_string(getpid()) + ".aof";
    std::string dir;
    if (auto slash = path_.rfind('/'); slash != std::string::npos) dir = path_.substr(0, slash + 1);
    temp = dir + temp;  // same directory, so rename() is atomic

    pid_t pid = fork();
    if (pid < 0) {
        err = std::string("ERR fork failed: ") + std::strerror(errno);
        return false;
    }
    if (pid == 0) {
        // Child: the address space is a copy-on-write snapshot of the parent,
        // frozen at the moment of fork(). Serialize it and exit.
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        _exit(write_snapshot(db, temp) ? 0 : 1);
    }
    child_ = pid;
    temp_path_ = temp;
    rewrite_buf_.clear();
    log_info("background AOF rewrite started by pid %d", static_cast<int>(pid));
    return true;
}

void Aof::finish_rewrite(bool child_ok) {
    child_ = -1;
    if (!child_ok) {
        log_error("background AOF rewrite failed");
        rewrite_failed_ms_ = now_ms();
        ::unlink(temp_path_.c_str());
        rewrite_buf_.clear();
        return;
    }

    // Everything appended since fork() is in rewrite_buf_. Flush the regular
    // buffer to the old file first, so nothing is left in buf_ that would
    // be written to the new file a second time.
    flush();

    int tfd = ::open(temp_path_.c_str(), O_WRONLY | O_APPEND);
    bool ok = tfd >= 0 && write_all(tfd, rewrite_buf_.data(), rewrite_buf_.size()) &&
              ::fsync(tfd) == 0 && ::rename(temp_path_.c_str(), path_.c_str()) == 0;
    rewrite_buf_.clear();
    if (!ok) {
        log_error("cannot install rewritten AOF: %s", std::strerror(errno));
        rewrite_failed_ms_ = now_ms();
        if (tfd >= 0) ::close(tfd);
        ::unlink(temp_path_.c_str());
        return;
    }

    // The temp fd now refers to the live log path: switch appends to it.
    ::close(fd_);
    fd_ = tfd;
    struct stat st;
    if (fstat(fd_, &st) == 0) current_size_ = base_size_ = static_cast<size_t>(st.st_size);
    unsynced_ = false;
    log_info("background AOF rewrite finished; new size %zu bytes", current_size_);
}

void Aof::shutdown() {
    if (child_ > 0) {
        kill(child_, SIGKILL);
        waitpid(child_, nullptr, 0);
        ::unlink(temp_path_.c_str());
        child_ = -1;
    }
    if (fd_ >= 0) {
        flush();
        unsynced_ = true;
        if (::fsync(fd_) != 0) log_error("AOF fsync failed: %s", std::strerror(errno));
        ::close(fd_);
        fd_ = -1;
    }
}
