// Append-only file persistence.
//
// Every write command that changes the dataset is appended to the file in
// RESP form and replayed on startup. All writes happen on the server thread:
// commands append to an in-memory buffer, and the buffer is written to the
// file once per event-loop iteration, before any replies go out. So a client
// never sees an acknowledgement for a write the OS has not been handed yet.
//
// The log is compacted by a background rewrite: fork() a child that
// serializes a copy-on-write snapshot of the keyspace to a temp file while
// the parent keeps serving clients and buffers the writes that happen in the
// meantime. When the child exits, the parent appends that buffer to the temp
// file and atomically rename()s it over the old log.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "db.h"

enum class FsyncPolicy { Always, EverySec, No };

class Aof {
public:
    Aof(std::string path, FsyncPolicy policy, size_t rewrite_min_size);
    ~Aof();

    Aof(const Aof&) = delete;
    Aof& operator=(const Aof&) = delete;

    // Replay the log, calling apply(argv) for each command; apply returns
    // false for a command it does not know. A partially written command at
    // the end of the file (e.g. after a crash) is cut off with a warning;
    // anything else malformed fails the load.
    bool load(const std::function<bool(const std::vector<std::string>&)>& apply,
              size_t& commands_loaded, std::string& err);

    bool open(std::string& err);  // open (or create) the log for appending

    void append(const std::vector<std::string>& argv);

    // Write buffered commands to the file (and fsync under "always").
    void flush();

    // Called every server tick: fsync under "everysec", reap a finished
    // rewrite child, and start an automatic rewrite when the log has grown.
    void cron(const Db& db);

    bool start_rewrite(const Db& db, std::string& err);
    void shutdown();  // flush + fsync + stop any rewrite in progress

    bool rewrite_in_progress() const { return child_ > 0; }
    size_t current_size() const { return current_size_; }
    size_t base_size() const { return base_size_; }
    const char* policy_name() const;
    const std::string& path() const { return path_; }

private:
    void finish_rewrite(bool child_ok);
    void fsync_now();

    std::string path_;
    FsyncPolicy policy_;
    size_t rewrite_min_size_;

    int fd_ = -1;
    std::string buf_;          // commands not yet written to the file
    size_t current_size_ = 0;  // bytes in the file + buffered
    size_t base_size_ = 0;     // size right after the last load / rewrite
    bool unsynced_ = false;
    int64_t last_fsync_ms_ = 0;

    pid_t child_ = -1;          // rewrite child, if any
    int64_t rewrite_failed_ms_ = 0;  // back off auto-rewrite after a failure
    std::string temp_path_;
    std::string rewrite_buf_;   // writes that happened while the child was running
};
