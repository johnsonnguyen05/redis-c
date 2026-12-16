// A thin readiness-notification wrapper over kqueue (macOS / BSD) and
// epoll (Linux). Both are level-triggered here: an fd keeps being reported
// for as long as it is readable / writable, which keeps the server logic
// simple and fair (each ready client gets one bounded read per iteration).
#pragma once

#include <vector>

enum EventMask : int {
    kEventNone = 0,
    kEventRead = 1 << 0,
    kEventWrite = 1 << 1,
};

struct FiredEvent {
    int fd;
    int mask;  // kEventRead and/or kEventWrite
};

class EventLoop {
public:
    EventLoop();
    ~EventLoop();
    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    // Set the full interest mask for fd (kEventNone unregisters it).
    bool set_interest(int fd, int mask);
    int interest(int fd) const;

    // Wait up to timeout_ms for events. Returns the number of events stored
    // in `fired` (0 on timeout or EINTR, -1 on error).
    int poll(int timeout_ms, std::vector<FiredEvent>& fired);

    static const char* backend_name();

private:
    int poll_fd_ = -1;
    std::vector<int> masks_;  // current interest per fd
};
