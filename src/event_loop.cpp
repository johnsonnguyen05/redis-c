#include "event_loop.h"

#include <unistd.h>

#include <cerrno>
#include <stdexcept>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define USE_KQUEUE 1
#include <sys/event.h>
#elif defined(__linux__)
#define USE_EPOLL 1
#include <sys/epoll.h>
#else
#error "unsupported platform: need kqueue or epoll"
#endif

namespace {
constexpr int kMaxEventsPerPoll = 1024;
}

EventLoop::EventLoop() {
#if USE_KQUEUE
    poll_fd_ = kqueue();
#else
    poll_fd_ = epoll_create1(EPOLL_CLOEXEC);
#endif
    if (poll_fd_ < 0) throw std::runtime_error("cannot create event loop");
}

EventLoop::~EventLoop() {
    if (poll_fd_ >= 0) close(poll_fd_);
}

const char* EventLoop::backend_name() {
#if USE_KQUEUE
    return "kqueue";
#else
    return "epoll";
#endif
}

int EventLoop::interest(int fd) const {
    return fd >= 0 && static_cast<size_t>(fd) < masks_.size() ? masks_[fd] : kEventNone;
}

bool EventLoop::set_interest(int fd, int mask) {
    if (fd < 0) return false;
    if (static_cast<size_t>(fd) >= masks_.size()) masks_.resize(fd + 1, kEventNone);
    int old = masks_[fd];
    if (old == mask) return true;

#if USE_KQUEUE
    // kqueue tracks read and write as separate filters: add/delete each one
    // that changed, in a single kevent() call.
    struct kevent changes[2];
    int n = 0;
    if ((old ^ mask) & kEventRead) {
        EV_SET(&changes[n++], fd, EVFILT_READ, (mask & kEventRead) ? EV_ADD : EV_DELETE, 0, 0,
               nullptr);
    }
    if ((old ^ mask) & kEventWrite) {
        EV_SET(&changes[n++], fd, EVFILT_WRITE, (mask & kEventWrite) ? EV_ADD : EV_DELETE, 0, 0,
               nullptr);
    }
    if (kevent(poll_fd_, changes, n, nullptr, 0, nullptr) < 0) return false;
#else
    epoll_event ev{};
    ev.data.fd = fd;
    if (mask & kEventRead) ev.events |= EPOLLIN;
    if (mask & kEventWrite) ev.events |= EPOLLOUT;
    int op = old == kEventNone ? EPOLL_CTL_ADD : (mask == kEventNone ? EPOLL_CTL_DEL : EPOLL_CTL_MOD);
    if (epoll_ctl(poll_fd_, op, fd, &ev) < 0) return false;
#endif

    masks_[fd] = mask;
    return true;
}

int EventLoop::poll(int timeout_ms, std::vector<FiredEvent>& fired) {
    fired.clear();
#if USE_KQUEUE
    struct kevent events[kMaxEventsPerPoll];
    timespec ts;
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
    int n = kevent(poll_fd_, nullptr, 0, events, kMaxEventsPerPoll, timeout_ms < 0 ? nullptr : &ts);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        int fd = static_cast<int>(events[i].ident);
        int mask = events[i].filter == EVFILT_READ ? kEventRead : kEventWrite;
        // EOF / errors are delivered as readable, so the read path sees them.
        if (events[i].flags & (EV_EOF | EV_ERROR)) mask |= kEventRead;
        fired.push_back({fd, mask});
    }
#else
    epoll_event events[kMaxEventsPerPoll];
    int n = epoll_wait(poll_fd_, events, kMaxEventsPerPoll, timeout_ms);
    if (n < 0) return errno == EINTR ? 0 : -1;
    for (int i = 0; i < n; i++) {
        int mask = 0;
        if (events[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) mask |= kEventRead;
        if (events[i].events & EPOLLOUT) mask |= kEventWrite;
        fired.push_back({events[i].data.fd, mask});
    }
#endif
    return static_cast<int>(fired.size());
}
