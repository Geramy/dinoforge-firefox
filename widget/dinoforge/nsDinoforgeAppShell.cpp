/*
 * ports/firefox/widget/dinoforge/nsDinoforgeAppShell.cpp
 *
 * Implements Gecko's native DinoForgeOS main event loop over `df_epoll_wait` + `df_eventfd`.
 */
#include "nsDinoforgeAppShell.h"

#include <algorithm>

#if defined(__has_include)
#if __has_include(<dinoforge/firefox_posix.h>)
#include <dinoforge/firefox_posix.h>
#ifndef DF_EPOLL_API_DEFINED
#define DF_EPOLL_API_DEFINED 1
#endif
#endif
#endif

#ifndef DF_EPOLL_API_DEFINED
#define DF_EPOLL_API_DEFINED 1
extern "C" {
#define DF_EPOLLIN        0x001u
#define DF_EPOLLOUT       0x004u
#define DF_EPOLLERR       0x008u
#define DF_EPOLLHUP       0x010u
#define DF_EPOLL_CTL_ADD  1
#define DF_EPOLL_CTL_DEL  2
#define DF_EPOLL_CLOEXEC  0x80000
#define DF_EFD_NONBLOCK   0x00800
#define DF_EFD_CLOEXEC    0x80000

typedef union df_epoll_data {
    void*    ptr;
    int      fd;
    uint32_t u32;
    uint64_t u64;
} df_epoll_data_t;

typedef struct df_epoll_event {
    uint32_t        events;
    uint32_t        _pad;
    df_epoll_data_t data;
} df_epoll_event_t;

int df_epoll_create1(int flags);
int df_epoll_ctl(int epfd, int op, int fd, const df_epoll_event_t* event);
int df_epoll_wait(int epfd, df_epoll_event_t* events, int maxevents, int timeout_ms);
int df_epoll_close(int epfd);

int df_eventfd(uint32_t initval, int flags);
int df_eventfd_write(int efd, uint64_t value);
int df_eventfd_read(int efd, uint64_t* out_value);
int df_eventfd_close(int efd);
}
#endif

namespace mozilla::widget::dinoforge {

nsDinoforgeAppShell::nsDinoforgeAppShell()
    : mEpollFd(-1),
      mWakeupFd(-1),
      mInitialized(false),
      mExiting(false),
      mWakeupsHandled(0),
      mTasksExecuted(0),
      mShellEventsProcessed(0) {}

nsDinoforgeAppShell::~nsDinoforgeAppShell() {
    Shutdown();
}

bool nsDinoforgeAppShell::Init() {
    if (mInitialized) return true;

    mEpollFd = df_epoll_create1(DF_EPOLL_CLOEXEC);
    if (mEpollFd < 0) return false;

    mWakeupFd = df_eventfd(0u, DF_EFD_NONBLOCK | DF_EFD_CLOEXEC);
    if (mWakeupFd < 0) {
        df_epoll_close(mEpollFd);
        mEpollFd = -1;
        return false;
    }

    df_epoll_event_t ev{};
    ev.events = DF_EPOLLIN;
    ev.data.fd = mWakeupFd;
    if (df_epoll_ctl(mEpollFd, DF_EPOLL_CTL_ADD, mWakeupFd, &ev) != 0) {
        df_eventfd_close(mWakeupFd);
        df_epoll_close(mEpollFd);
        mWakeupFd = -1;
        mEpollFd = -1;
        return false;
    }

    mInitialized = true;
    mExiting = false;
    return true;
}

void nsDinoforgeAppShell::Shutdown() noexcept {
    if (!mInitialized) return;
    for (const auto& w : mWatchedFds) {
        df_epoll_ctl(mEpollFd, DF_EPOLL_CTL_DEL, w.fd, nullptr);
    }
    mWatchedFds.clear();
    mWindows.clear();
    mTasks.clear();

    if (mWakeupFd >= 0) {
        df_epoll_ctl(mEpollFd, DF_EPOLL_CTL_DEL, mWakeupFd, nullptr);
        df_eventfd_close(mWakeupFd);
        mWakeupFd = -1;
    }
    if (mEpollFd >= 0) {
        df_epoll_close(mEpollFd);
        mEpollFd = -1;
    }
    mInitialized = false;
}

bool nsDinoforgeAppShell::AttachWindow(DinoforgeWindow* window) {
    if (!window) return false;
    auto it = std::find(mWindows.begin(), mWindows.end(), window);
    if (it == mWindows.end()) {
        mWindows.push_back(window);
    }
    return true;
}

void nsDinoforgeAppShell::DetachWindow(DinoforgeWindow* window) {
    mWindows.erase(std::remove(mWindows.begin(), mWindows.end(), window), mWindows.end());
}

bool nsDinoforgeAppShell::RegisterFd(
    int fd,
    uint32_t events,
    AppShellFdFn callback,
    void* user_data
) {
    if (!mInitialized || fd < 0 || !callback) return false;
    df_epoll_event_t ev{};
    ev.events = events;
    ev.data.fd = fd;
    if (df_epoll_ctl(mEpollFd, DF_EPOLL_CTL_ADD, fd, &ev) != 0) {
        return false;
    }
    mWatchedFds.push_back(WatchedFd{fd, callback, user_data});
    return true;
}

bool nsDinoforgeAppShell::UnregisterFd(int fd) {
    if (!mInitialized || fd < 0) return false;
    df_epoll_ctl(mEpollFd, DF_EPOLL_CTL_DEL, fd, nullptr);
    mWatchedFds.erase(
        std::remove_if(
            mWatchedFds.begin(),
            mWatchedFds.end(),
            [fd](const WatchedFd& w) { return w.fd == fd; }
        ),
        mWatchedFds.end()
    );
    return true;
}

bool nsDinoforgeAppShell::ScheduleNativeEventCallback() noexcept {
    if (!mInitialized || mWakeupFd < 0) return false;
    return df_eventfd_write(mWakeupFd, 1ull) == 0;
}

bool nsDinoforgeAppShell::PostTask(AppShellTaskFn fn, void* user_data) {
    if (!mInitialized || !fn) return false;
    mTasks.push_back(PendingTask{fn, user_data});
    return ScheduleNativeEventCallback();
}

uint32_t nsDinoforgeAppShell::ProcessNextNativeEvent(int timeout_ms) {
    if (!mInitialized) return 0u;

    uint32_t processed = 0u;

    /* 1. Poll kernel/libdino epoll set (wakeup eventfd + IPDL socketpairs) */
    df_epoll_event_t ready[16]{};
    const int n = df_epoll_wait(mEpollFd, ready, 16, timeout_ms);
    for (int i = 0; i < n; ++i) {
        const int fd = ready[i].data.fd;
        if (fd == mWakeupFd) {
            uint64_t val = 0u;
            if (df_eventfd_read(mWakeupFd, &val) == 0 && val > 0u) {
                mWakeupsHandled += val;
                processed++;
            }
            continue;
        }
        for (const auto& w : mWatchedFds) {
            if (w.fd == fd && w.callback) {
                w.callback(fd, ready[i].events, w.user_data);
                processed++;
                break;
            }
        }
    }

    /* 2. Run all queued Gecko main-thread tasks */
    std::vector<PendingTask> batch;
    batch.swap(mTasks);
    for (const auto& task : batch) {
        if (task.fn) {
            task.fn(task.user_data);
            mTasksExecuted++;
            processed++;
        }
    }

    /* 3. Drain DinoForgeOS Liquid Glass shell events for every attached window */
    for (DinoforgeWindow* win : mWindows) {
        if (!win) continue;
        const uint32_t evs = win->PollShellEvents();
        mShellEventsProcessed += evs;
        processed += evs;
    }

    return processed;
}

} // namespace mozilla::widget::dinoforge
