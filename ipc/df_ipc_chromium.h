#pragma once
/*
 * ports/firefox/ipc/df_ipc_chromium.h
 *
 * DinoForgeOS native Gecko IPDL / `ipc/chromium` platform layer:
 *  - `MessagePumpEpoll`: `df_epoll` (`110..112`) + `eventfd` (`113`) event loop
 *    with uniform 16-byte `df_epoll_event_abi_t` / `struct epoll_event`
 *  - `ProcessLauncher`: zero-fork `posix_spawn` (`DF_SYS_TASK_SPAWN_EX = 27`)
 *  - `IpdlChannel`: `AF_UNIX` `socketpair` (`114`) + `sendmsg`/`recvmsg` (`115`/`116`)
 *    with `SCM_RIGHTS` capability & VMO handle passing
 *  - `SharedVmo`: `DF_SYS_VMO_CREATE` (`16`), `VmoMap` (`17`), `VmoUnmap` (`18`),
 *    `VmoProtect` (`109`) W^X enforcement
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace df_ipc {

inline constexpr uint32_t kMaxPayloadBytes = 65536u;
inline constexpr uint32_t kMaxScmRights    = 16u;
inline constexpr uint32_t kIpdlMagic       = 0x4950444Cu; /* "IPDL" */

struct IpdlHeader {
    uint32_t magic;
    uint32_t payload_len;
    int32_t  routing_id;
    uint32_t msg_type;
    uint32_t num_handles;
    uint32_t seq;
};

struct IpdlPacket {
    IpdlHeader            header{};
    std::vector<uint8_t>  payload;
    std::vector<uint32_t> caps;
};

class SharedVmo {
public:
    SharedVmo() = default;
    ~SharedVmo();

    SharedVmo(const SharedVmo&) = delete;
    SharedVmo& operator=(const SharedVmo&) = delete;
    SharedVmo(SharedVmo&& other) noexcept;
    SharedVmo& operator=(SharedVmo&& other) noexcept;

    static bool Create(size_t size_bytes, SharedVmo& out);
    static bool AdoptAndMap(uint32_t cap_id, size_t size_bytes, bool read_only, SharedVmo& out);

    bool FreezeReadOnly();
    void Close() noexcept;
    void Detach() noexcept;

    uint32_t cap() const noexcept { return cap_id_; }
    void*    data() noexcept { return addr_; }
    const void* data() const noexcept { return addr_; }
    size_t   size() const noexcept { return size_; }
    bool     is_valid() const noexcept { return cap_id_ != 0u && addr_ != nullptr; }

private:
    uint32_t cap_id_{0u};
    void*    addr_{nullptr};
    size_t   size_{0u};
    bool     read_only_{false};
};

class IpdlChannel {
public:
    IpdlChannel() = default;
    ~IpdlChannel();

    IpdlChannel(const IpdlChannel&) = delete;
    IpdlChannel& operator=(const IpdlChannel&) = delete;
    IpdlChannel(IpdlChannel&& other) noexcept;
    IpdlChannel& operator=(IpdlChannel&& other) noexcept;

    static bool CreatePair(IpdlChannel& a, IpdlChannel& b, bool nonblocking = true);
    static IpdlChannel FromCap(uint32_t cap_id);

    void Close() noexcept;
    uint32_t cap() const noexcept { return cap_id_; }
    bool is_open() const noexcept { return cap_id_ != 0u; }

    bool Send(
        uint32_t        msg_type,
        int32_t         routing_id,
        const void*     data,
        size_t          len,
        const uint32_t* rights_caps = nullptr,
        size_t          rights_count = 0u
    );

    /* Blocks cleanly in `DF_SYS_EPOLL_WAIT` (zero busy-spin) until readable or timeout_ms. */
    bool Recv(IpdlPacket& out_pkt, int timeout_ms = 5000);

private:
    uint32_t cap_id_{0u};
    uint32_t next_seq_{1u};
};

class MessagePumpEpoll {
public:
    class Watcher {
    public:
        virtual ~Watcher() = default;
        virtual void OnCapReadable(uint32_t cap_id) = 0;
        virtual void OnCapWritable(uint32_t cap_id) = 0;
    };

    MessagePumpEpoll() = default;
    ~MessagePumpEpoll();

    MessagePumpEpoll(const MessagePumpEpoll&) = delete;
    MessagePumpEpoll& operator=(const MessagePumpEpoll&) = delete;

    bool Init();
    void Shutdown() noexcept;

    bool WatchCap(uint32_t cap_id, uint32_t epoll_events, Watcher* watcher);
    bool UnwatchCap(uint32_t cap_id);
    bool ScheduleWork();

    /* Waits via `DF_SYS_EPOLL_WAIT` (zero busy-spin) and dispatches ready watchers + wakeups. */
    int RunOnce(int timeout_ms);
    uint64_t WakeupsHandled() const noexcept { return wakeups_handled_; }

private:
    struct Entry {
        uint32_t cap_id;
        Watcher* watcher;
    };
    uint32_t           epoll_cap_{0u};
    uint32_t           wakeup_efd_cap_{0u};
    std::vector<Entry> entries_;
    uint64_t           wakeups_handled_{0u};
};

struct SpawnOptions {
    std::vector<std::string> argv;
    std::vector<std::string> extra_env;
};

/* Zero-fork child process spawn via `posix_spawn` -> `DF_SYS_TASK_SPAWN_EX` (27). */
bool SpawnChildProcess(const SpawnOptions& opts, int& out_pid);
bool WaitChildProcess(int pid, int& out_exit_code);

} // namespace df_ipc
