/*
 * ports/firefox/widget/dinoforge/nsAppShell.cpp
 *
 * Implements Gecko's native DinoForgeOS main event loop over `df_epoll` + `df_eventfd`
 * + `DfWindowHandle::event_channel` with zero busy-spin polling.
 */
#include "nsAppShell.h"

#include <algorithm>

#if defined(__dinoforge__) && !defined(DF_STANDALONE_SHIM) && !defined(DF_HOST_TEST)
#include <dinoforge/abi.h>
#define DF_APPSHELL_USE_KERNEL_ABI 1
#elif defined(__has_include)
#if __has_include(<dinoforge/firefox_posix.h>)
#include <dinoforge/firefox_posix.h>
#ifndef DF_EPOLL_API_DEFINED
#define DF_EPOLL_API_DEFINED 1
#endif
#endif
#endif

#if !defined(DF_APPSHELL_USE_KERNEL_ABI) && !defined(DF_EPOLL_API_DEFINED)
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

namespace {

int sys_epoll_create() noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    const df_ssize_t r = df_syscall6(DF_SYS_EPOLL_CREATE, DF_EPOLL_CLOEXEC, 0, 0, 0, 0, 0);
    return (r < 0) ? -1 : static_cast<int>(r);
#else
    return df_epoll_create1(DF_EPOLL_CLOEXEC);
#endif
}

int sys_epoll_ctl(int epfd, int op, int fd, uint32_t events, uint64_t data) noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    df_epoll_event_abi_t ev{};
    ev.events = events;
    ev.data = data;
    const df_ssize_t r = df_syscall6(
        DF_SYS_EPOLL_CTL,
        static_cast<uint64_t>(epfd),
        static_cast<uint64_t>(op),
        static_cast<uint64_t>(fd),
        (op == DF_EPOLL_CTL_DEL) ? 0ull : reinterpret_cast<uint64_t>(&ev),
        0, 0
    );
    return (r < 0) ? -1 : 0;
#else
    df_epoll_event_t ev{};
    ev.events = events;
    ev.data.u64 = data;
    return df_epoll_ctl(epfd, op, fd, (op == DF_EPOLL_CTL_DEL) ? nullptr : &ev);
#endif
}

int sys_epoll_wait(int epfd, uint32_t* out_events, uint64_t* out_data, int maxevents, int timeout_ms) noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    df_epoll_event_abi_t ready[16]{};
    const int cap = std::min(maxevents, 16);
    const df_ssize_t r = df_syscall6(
        DF_SYS_EPOLL_WAIT,
        static_cast<uint64_t>(epfd),
        reinterpret_cast<uint64_t>(ready),
        static_cast<uint64_t>(cap),
        static_cast<uint64_t>(static_cast<int64_t>(timeout_ms)),
        0, 0
    );
    if (r <= 0) return static_cast<int>(r);
    for (int i = 0; i < static_cast<int>(r); ++i) {
        out_events[i] = ready[i].events;
        out_data[i] = ready[i].data;
    }
    return static_cast<int>(r);
#else
    df_epoll_event_t ready[16]{};
    const int cap = std::min(maxevents, 16);
    const int r = df_epoll_wait(epfd, ready, cap, timeout_ms);
    for (int i = 0; i < r; ++i) {
        out_events[i] = ready[i].events;
        out_data[i] = ready[i].data.u64;
    }
    return r;
#endif
}

void sys_epoll_close(int epfd) noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    if (epfd >= 0) df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(epfd), 0, 0, 0, 0, 0);
#else
    if (epfd >= 0) df_epoll_close(epfd);
#endif
}

int sys_eventfd_create() noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    const df_ssize_t r = df_syscall6(DF_SYS_EVENTFD, 0, DF_EFD_NONBLOCK | DF_EFD_CLOEXEC, 0, 0, 0, 0);
    return (r < 0) ? -1 : static_cast<int>(r);
#else
    return df_eventfd(0u, DF_EFD_NONBLOCK | DF_EFD_CLOEXEC);
#endif
}

bool sys_eventfd_write(int efd, uint64_t val) noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    const df_ssize_t r = df_syscall6(
        DF_SYS_FS_WRITE,
        static_cast<uint64_t>(efd),
        reinterpret_cast<uint64_t>(&val),
        sizeof(val),
        0, 0, 0
    );
    return r == static_cast<df_ssize_t>(sizeof(val));
#else
    return df_eventfd_write(efd, val) == 0;
#endif
}

bool sys_eventfd_read(int efd, uint64_t* out_val) noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    uint64_t val = 0u;
    const df_ssize_t r = df_syscall6(
        DF_SYS_FS_READ,
        static_cast<uint64_t>(efd),
        reinterpret_cast<uint64_t>(&val),
        sizeof(val),
        0, 0, 0
    );
    if (r == static_cast<df_ssize_t>(sizeof(val))) {
        *out_val = val;
        return true;
    }
    return false;
#else
    return df_eventfd_read(efd, out_val) == 0;
#endif
}

void sys_eventfd_close(int efd) noexcept {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    if (efd >= 0) df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(efd), 0, 0, 0, 0, 0);
#else
    if (efd >= 0) df_eventfd_close(efd);
#endif
}

} // namespace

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

    mEpollFd = sys_epoll_create();
    if (mEpollFd < 0) return false;

    mWakeupFd = sys_eventfd_create();
    if (mWakeupFd < 0) {
        sys_epoll_close(mEpollFd);
        mEpollFd = -1;
        return false;
    }

    if (sys_epoll_ctl(mEpollFd, DF_EPOLL_CTL_ADD, mWakeupFd, DF_EPOLLIN, static_cast<uint64_t>(mWakeupFd)) != 0) {
        sys_eventfd_close(mWakeupFd);
        sys_epoll_close(mEpollFd);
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
        sys_epoll_ctl(mEpollFd, DF_EPOLL_CTL_DEL, w.fd, 0u, 0ull);
    }
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    for (DinoforgeWindow* win : mWindows) {
        if (win && win->Surface().IsAttached() && win->Surface().Handle().event_channel > 0u) {
            sys_epoll_ctl(
                mEpollFd,
                DF_EPOLL_CTL_DEL,
                static_cast<int>(win->Surface().Handle().event_channel),
                0u, 0ull
            );
        }
    }
#endif
    mWatchedFds.clear();
    mWindows.clear();
    mTasks.clear();

    if (mWakeupFd >= 0) {
        sys_epoll_ctl(mEpollFd, DF_EPOLL_CTL_DEL, mWakeupFd, 0u, 0ull);
        sys_eventfd_close(mWakeupFd);
        mWakeupFd = -1;
    }
    if (mEpollFd >= 0) {
        sys_epoll_close(mEpollFd);
        mEpollFd = -1;
    }
    mInitialized = false;
}

bool nsDinoforgeAppShell::AttachWindow(DinoforgeWindow* window) {
    if (!window) return false;
    auto it = std::find(mWindows.begin(), mWindows.end(), window);
    if (it == mWindows.end()) {
        mWindows.push_back(window);
#ifdef DF_APPSHELL_USE_KERNEL_ABI
        if (mInitialized && window->Surface().IsAttached() && window->Surface().Handle().event_channel > 0u) {
            const int ev_cap = static_cast<int>(window->Surface().Handle().event_channel);
            (void)sys_epoll_ctl(
                mEpollFd,
                DF_EPOLL_CTL_ADD,
                ev_cap,
                DF_EPOLLIN,
                static_cast<uint64_t>(ev_cap)
            );
        }
#endif
    }
    return true;
}

void nsDinoforgeAppShell::DetachWindow(DinoforgeWindow* window) {
#ifdef DF_APPSHELL_USE_KERNEL_ABI
    if (mInitialized && window && window->Surface().IsAttached() && window->Surface().Handle().event_channel > 0u) {
        sys_epoll_ctl(
            mEpollFd,
            DF_EPOLL_CTL_DEL,
            static_cast<int>(window->Surface().Handle().event_channel),
            0u, 0ull
        );
    }
#endif
    mWindows.erase(std::remove(mWindows.begin(), mWindows.end(), window), mWindows.end());
}

bool nsDinoforgeAppShell::RegisterFd(
    int fd,
    uint32_t events,
    AppShellFdFn callback,
    void* user_data
) {
    if (!mInitialized || fd < 0 || !callback) return false;
    if (sys_epoll_ctl(mEpollFd, DF_EPOLL_CTL_ADD, fd, events, static_cast<uint64_t>(fd)) != 0) {
        return false;
    }
    mWatchedFds.push_back(WatchedFd{fd, callback, user_data});
    return true;
}

bool nsDinoforgeAppShell::UnregisterFd(int fd) {
    if (!mInitialized || fd < 0) return false;
    sys_epoll_ctl(mEpollFd, DF_EPOLL_CTL_DEL, fd, 0u, 0ull);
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
    return sys_eventfd_write(mWakeupFd, 1ull);
}

bool nsDinoforgeAppShell::PostTask(AppShellTaskFn fn, void* user_data) {
    if (!mInitialized || !fn) return false;
    mTasks.push_back(PendingTask{fn, user_data});
    return ScheduleNativeEventCallback();
}

uint32_t nsDinoforgeAppShell::ProcessNextNativeEvent(int timeout_ms) {
    if (!mInitialized) return 0u;

    uint32_t processed = 0u;

    /* 1. Block cleanly in kernel/libdino epoll_wait (zero busy-spin!) */
    uint32_t ready_events[16]{};
    uint64_t ready_data[16]{};
    const int n = sys_epoll_wait(mEpollFd, ready_events, ready_data, 16, timeout_ms);
    for (int i = 0; i < n; ++i) {
        const int fd = static_cast<int>(ready_data[i]);
        if (fd == mWakeupFd) {
            uint64_t val = 0u;
            if (sys_eventfd_read(mWakeupFd, &val) && val > 0u) {
                mWakeupsHandled += val;
                processed++;
            }
            continue;
        }
        bool handled_by_fd = false;
        for (const auto& w : mWatchedFds) {
            if (w.fd == fd && w.callback) {
                w.callback(fd, ready_events[i], w.user_data);
                processed++;
                handled_by_fd = true;
                break;
            }
        }
        if (handled_by_fd) continue;

        for (DinoforgeWindow* win : mWindows) {
            if (win && win->Surface().IsAttached() &&
                static_cast<int>(win->Surface().Handle().event_channel) == fd) {
                const uint32_t evs = win->PollShellEvents();
                mShellEventsProcessed += evs;
                processed += evs;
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

    /* 3. Drain any already-queued shell events on attached windows */
    for (DinoforgeWindow* win : mWindows) {
        if (!win) continue;
        const uint32_t evs = win->PollShellEvents();
        mShellEventsProcessed += evs;
        processed += evs;
    }

    return processed;
}

} // namespace mozilla::widget::dinoforge

#ifdef MOZILLA_INTERNAL_API
nsresult nsAppShell::Init() {
    if (!mNativeShell.Init()) {
        return NS_ERROR_FAILURE;
    }
    return nsBaseAppShell::Init();
}

NS_IMETHODIMP nsAppShell::Run() {
    return nsBaseAppShell::Run();
}

NS_IMETHODIMP nsAppShell::Exit() {
    mNativeShell.Exit();
    return nsBaseAppShell::Exit();
}

void nsAppShell::ScheduleNativeEventCallback() {
    mNativeShell.ScheduleNativeEventCallback();
}

bool nsAppShell::ProcessNextNativeEvent(bool aMayWait) {
    const int timeout_ms = aMayWait ? 16 : 0;
    const uint32_t count = mNativeShell.ProcessNextNativeEvent(timeout_ms);
    if (mNativeShell.WakeupsHandled() > 0u) {
        NativeEventCallback();
    }
    return count > 0u;
}
#endif
