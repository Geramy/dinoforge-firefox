#pragma once
/*
 * ports/firefox/widget/dinoforge/nsDinoforgeAppShell.h
 *
 * Native Mozilla Gecko `nsAppShell` main event loop for DinoForgeOS.
 * Driven directly by `df_epoll_wait` + `df_eventfd` wakeup + `DinoforgeWindow::PollShellEvents()`
 * without GTK, GLib, X11, or Wayland.
 */
#include "nsDinoforgeWidget.h"

#include <stddef.h>
#include <stdint.h>
#include <vector>

namespace mozilla::widget::dinoforge {

using AppShellTaskFn = void (*)(void* user_data);
using AppShellFdFn   = void (*)(int fd, uint32_t revents, void* user_data);

class nsDinoforgeAppShell {
public:
    nsDinoforgeAppShell();
    ~nsDinoforgeAppShell();

    nsDinoforgeAppShell(const nsDinoforgeAppShell&) = delete;
    nsDinoforgeAppShell& operator=(const nsDinoforgeAppShell&) = delete;

    bool Init();
    void Shutdown() noexcept;

    bool IsInitialized() const noexcept { return mInitialized; }
    int EpollFd() const noexcept { return mEpollFd; }
    int WakeupFd() const noexcept { return mWakeupFd; }

    bool AttachWindow(DinoforgeWindow* window);
    void DetachWindow(DinoforgeWindow* window);

    bool RegisterFd(int fd, uint32_t events, AppShellFdFn callback, void* user_data);
    bool UnregisterFd(int fd);

    /// Queues a Gecko runnable and signals `df_eventfd_write` to wake `df_epoll_wait`.
    bool PostTask(AppShellTaskFn fn, void* user_data);

    /// Signals wakeup without queuing a task (equivalent to `ScheduleNativeEventCallback`).
    bool ScheduleNativeEventCallback() noexcept;

    /// Runs one iteration of Gecko's event pump: `df_epoll_wait` -> wakeup/FD dispatch
    /// -> queued Gecko tasks -> `DinoforgeWindow::PollShellEvents()`.
    uint32_t ProcessNextNativeEvent(int timeout_ms);

    void Exit() noexcept {
        mExiting = true;
        ScheduleNativeEventCallback();
    }
    bool IsExiting() const noexcept { return mExiting; }

    uint64_t WakeupsHandled() const noexcept { return mWakeupsHandled; }
    uint64_t TasksExecuted() const noexcept { return mTasksExecuted; }
    uint64_t ShellEventsProcessed() const noexcept { return mShellEventsProcessed; }

private:
    struct PendingTask {
        AppShellTaskFn fn;
        void*          user_data;
    };

    struct WatchedFd {
        int          fd;
        AppShellFdFn callback;
        void*        user_data;
    };

    int                           mEpollFd;
    int                           mWakeupFd;
    bool                          mInitialized;
    bool                          mExiting;
    uint64_t                      mWakeupsHandled;
    uint64_t                      mTasksExecuted;
    uint64_t                      mShellEventsProcessed;
    std::vector<DinoforgeWindow*> mWindows;
    std::vector<WatchedFd>        mWatchedFds;
    std::vector<PendingTask>      mTasks;
};

} // namespace mozilla::widget::dinoforge
