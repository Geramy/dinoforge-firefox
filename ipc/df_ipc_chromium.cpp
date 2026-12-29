/*
 * ports/firefox/ipc/df_ipc_chromium.cpp
 *
 * Implements DinoForgeOS's native Gecko `ipc/chromium` platform primitives:
 *  - `MessagePumpEpoll` over `DF_SYS_EPOLL_{CREATE,CTL,WAIT}` + `DF_SYS_EVENTFD`
 *  - `IpdlChannel` over `DF_SYS_SOCKETPAIR` + `DF_SYS_SOCKET_{SENDMSG,RECVMSG}` (`SCM_RIGHTS`)
 *  - `SharedVmo` over `DF_SYS_VMO_{CREATE,MAP,UNMAP,PROTECT}` (strict W^X)
 *  - `SpawnChildProcess` over zero-fork `posix_spawn` (`DF_SYS_TASK_SPAWN_EX`)
 */
#include "df_ipc_chromium.h"

#include <dinoforge/abi.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace df_ipc {

namespace {

static_assert(sizeof(df_epoll_event_abi_t) == 16,
              "DinoForgeOS uniform 16-byte EpollEvent ABI mismatch");
static_assert(sizeof(struct epoll_event) == 16,
              "musl struct epoll_event must match uniform 16-byte kernel ABI");

struct KernelIoVec {
    uint64_t base;
    size_t   len;
};

inline size_t align_page(size_t sz) noexcept {
    return (sz + 4095u) & ~size_t(4095u);
}

} // namespace

// ---------------------------------------------------------------------------
// SharedVmo (`DF_SYS_VMO_CREATE` / `VmoMap` / `VmoUnmap` / `VmoProtect`)
// ---------------------------------------------------------------------------

SharedVmo::~SharedVmo() {
    Close();
}

SharedVmo::SharedVmo(SharedVmo&& other) noexcept
    : cap_id_(other.cap_id_),
      addr_(other.addr_),
      size_(other.size_),
      read_only_(other.read_only_) {
    other.cap_id_ = 0u;
    other.addr_ = nullptr;
    other.size_ = 0u;
    other.read_only_ = false;
}

SharedVmo& SharedVmo::operator=(SharedVmo&& other) noexcept {
    if (this != &other) {
        Close();
        cap_id_ = other.cap_id_;
        addr_ = other.addr_;
        size_ = other.size_;
        read_only_ = other.read_only_;
        other.cap_id_ = 0u;
        other.addr_ = nullptr;
        other.size_ = 0u;
        other.read_only_ = false;
    }
    return *this;
}

bool SharedVmo::Create(size_t size_bytes, SharedVmo& out) {
    if (size_bytes == 0u) return false;
    const size_t aligned = align_page(size_bytes);
    const df_ssize_t cap = df_syscall6(DF_SYS_VMO_CREATE, aligned, 0, 0, 0, 0, 0);
    if (cap <= 0) return false;

    const df_ssize_t va = df_syscall6(
        DF_SYS_VMO_MAP,
        static_cast<uint64_t>(cap),
        static_cast<uint64_t>(DF_PROT_R | DF_PROT_W),
        0, 0, 0, 0
    );
    if (va <= 0) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(cap), 0, 0, 0, 0, 0);
        return false;
    }
    out.Close();
    out.cap_id_ = static_cast<uint32_t>(cap);
    out.addr_ = reinterpret_cast<void*>(static_cast<uintptr_t>(va));
    out.size_ = aligned;
    out.read_only_ = false;
    return true;
}

bool SharedVmo::AdoptAndMap(uint32_t cap_id, size_t size_bytes, bool read_only, SharedVmo& out) {
    if (cap_id == 0u || size_bytes == 0u) return false;
    const size_t aligned = align_page(size_bytes);
    const uint32_t prot = DF_PROT_R | (read_only ? 0u : DF_PROT_W);
    const df_ssize_t va = df_syscall6(
        DF_SYS_VMO_MAP,
        static_cast<uint64_t>(cap_id),
        static_cast<uint64_t>(prot),
        0, 0, 0, 0
    );
    if (va <= 0) return false;
    out.Close();
    out.cap_id_ = cap_id;
    out.addr_ = reinterpret_cast<void*>(static_cast<uintptr_t>(va));
    out.size_ = aligned;
    out.read_only_ = read_only;
    return true;
}

bool SharedVmo::FreezeReadOnly() {
    if (!is_valid()) return false;
    const df_ssize_t r = df_syscall6(
        DF_SYS_VMO_PROTECT,
        reinterpret_cast<uint64_t>(addr_),
        static_cast<uint64_t>(size_),
        static_cast<uint64_t>(DF_PROT_R),
        1ull /* is_va_mode */,
        0, 0
    );
    if (r == 0) {
        read_only_ = true;
        return true;
    }
    return false;
}

void SharedVmo::Close() noexcept {
    if (addr_ && size_ > 0u) {
        df_syscall6(
            DF_SYS_VMO_UNMAP,
            reinterpret_cast<uint64_t>(addr_),
            static_cast<uint64_t>(size_),
            0, 0, 0, 0
        );
        addr_ = nullptr;
    }
    if (cap_id_ != 0u) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(cap_id_), 0, 0, 0, 0, 0);
        cap_id_ = 0u;
    }
    size_ = 0u;
    read_only_ = false;
}

void SharedVmo::Detach() noexcept {
    if (cap_id_ != 0u) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(cap_id_), 0, 0, 0, 0, 0);
        cap_id_ = 0u;
    }
    addr_ = nullptr;
    size_ = 0u;
    read_only_ = false;
}

// ---------------------------------------------------------------------------
// IpdlChannel (`AF_UNIX` `socketpair` + `sendmsg`/`recvmsg` `SCM_RIGHTS`)
// ---------------------------------------------------------------------------

IpdlChannel::~IpdlChannel() {
    Close();
}

IpdlChannel::IpdlChannel(IpdlChannel&& other) noexcept
    : cap_id_(other.cap_id_), next_seq_(other.next_seq_) {
    other.cap_id_ = 0u;
    other.next_seq_ = 1u;
}

IpdlChannel& IpdlChannel::operator=(IpdlChannel&& other) noexcept {
    if (this != &other) {
        Close();
        cap_id_ = other.cap_id_;
        next_seq_ = other.next_seq_;
        other.cap_id_ = 0u;
        other.next_seq_ = 1u;
    }
    return *this;
}

bool IpdlChannel::CreatePair(IpdlChannel& a, IpdlChannel& b, bool nonblocking) {
    uint32_t caps[2] = {0u, 0u};
    const uint32_t stype = DF_SOCK_SEQPACKET | (nonblocking ? DF_SOCK_NONBLOCK : 0u);
    const df_ssize_t r = df_syscall6(
        DF_SYS_SOCKETPAIR,
        static_cast<uint64_t>(DF_AF_UNIX),
        static_cast<uint64_t>(stype),
        0,
        reinterpret_cast<uint64_t>(caps),
        0, 0
    );
    if (r < 0 || caps[0] == 0u || caps[1] == 0u) return false;
    a.Close();
    b.Close();
    a.cap_id_ = caps[0];
    b.cap_id_ = caps[1];
    return true;
}

IpdlChannel IpdlChannel::FromCap(uint32_t cap_id) {
    IpdlChannel ch;
    ch.cap_id_ = cap_id;
    return ch;
}

void IpdlChannel::Close() noexcept {
    if (cap_id_ != 0u) {
        df_syscall6(DF_SYS_NET_CLOSE, static_cast<uint64_t>(cap_id_), 0, 0, 0, 0, 0);
        cap_id_ = 0u;
    }
}

bool IpdlChannel::Send(
    uint32_t        msg_type,
    int32_t         routing_id,
    const void*     data,
    size_t          len,
    const uint32_t* rights_caps,
    size_t          rights_count
) {
    if (!is_open()) return false;
    if (len > kMaxPayloadBytes - sizeof(IpdlHeader)) return false;
    if (rights_count > kMaxScmRights) return false;
    if (len > 0u && !data) return false;
    if (rights_count > 0u && !rights_caps) return false;

    IpdlHeader hdr{};
    hdr.magic = kIpdlMagic;
    hdr.payload_len = static_cast<uint32_t>(len);
    hdr.routing_id = routing_id;
    hdr.msg_type = msg_type;
    hdr.num_handles = static_cast<uint32_t>(rights_count);
    hdr.seq = next_seq_++;

    KernelIoVec iovs[2];
    iovs[0].base = reinterpret_cast<uint64_t>(&hdr);
    iovs[0].len = sizeof(hdr);
    size_t iov_cnt = 1u;
    if (len > 0u) {
        iovs[1].base = reinterpret_cast<uint64_t>(data);
        iovs[1].len = len;
        iov_cnt = 2u;
    }

    df_socket_msg_desc_t desc{};
    desc.iov_ptr = reinterpret_cast<uint64_t>(iovs);
    desc.iov_count = iov_cnt;
    desc.rights_caps_ptr = reinterpret_cast<uint64_t>(rights_caps);
    desc.rights_count = rights_count;
    desc.flags = 0u;

    const df_ssize_t sent = df_syscall6(
        DF_SYS_SOCKET_SENDMSG,
        static_cast<uint64_t>(cap_id_),
        reinterpret_cast<uint64_t>(&desc),
        0, 0, 0, 0
    );
    return sent == static_cast<df_ssize_t>(sizeof(hdr) + len);
}

bool IpdlChannel::Recv(IpdlPacket& out_pkt, int timeout_ms) {
    if (!is_open()) return false;

    const df_ssize_t ep = df_syscall6(DF_SYS_EPOLL_CREATE, 0, 0, 0, 0, 0, 0);
    if (ep <= 0) return false;

    df_epoll_event_abi_t watch{};
    watch.events = DF_EPOLLIN;
    watch.data = static_cast<uint64_t>(cap_id_);
    if (df_syscall6(
            DF_SYS_EPOLL_CTL,
            static_cast<uint64_t>(ep),
            static_cast<uint64_t>(DF_EPOLL_CTL_ADD),
            static_cast<uint64_t>(cap_id_),
            reinterpret_cast<uint64_t>(&watch),
            0, 0
        ) != 0) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(ep), 0, 0, 0, 0, 0);
        return false;
    }

    df_epoll_event_abi_t ready{};
    const df_ssize_t n_ev = df_syscall6(
        DF_SYS_EPOLL_WAIT,
        static_cast<uint64_t>(ep),
        reinterpret_cast<uint64_t>(&ready),
        1u,
        static_cast<uint64_t>(static_cast<int64_t>(timeout_ms)),
        0, 0
    );
    df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(ep), 0, 0, 0, 0, 0);
    if (n_ev <= 0) return false;

    std::vector<uint8_t> buf(kMaxPayloadBytes, 0u);
    uint32_t caps_out[kMaxScmRights] = {};
    KernelIoVec iov{};
    iov.base = reinterpret_cast<uint64_t>(buf.data());
    iov.len = buf.size();

    df_socket_msg_desc_t desc{};
    desc.iov_ptr = reinterpret_cast<uint64_t>(&iov);
    desc.iov_count = 1u;
    desc.rights_caps_ptr = reinterpret_cast<uint64_t>(caps_out);
    desc.rights_count = kMaxScmRights;
    desc.flags = 0u;

    const df_ssize_t n = df_syscall6(
        DF_SYS_SOCKET_RECVMSG,
        static_cast<uint64_t>(cap_id_),
        reinterpret_cast<uint64_t>(&desc),
        0, 0, 0, 0
    );
    if (n < static_cast<df_ssize_t>(sizeof(IpdlHeader))) return false;

    IpdlHeader hdr{};
    std::memcpy(&hdr, buf.data(), sizeof(hdr));
    if (hdr.magic != kIpdlMagic) return false;
    if (static_cast<size_t>(n) < sizeof(hdr) + hdr.payload_len) return false;

    out_pkt.header = hdr;
    out_pkt.payload.assign(buf.data() + sizeof(hdr), buf.data() + sizeof(hdr) + hdr.payload_len);
    out_pkt.caps.assign(caps_out, caps_out + desc.rights_count);
    return true;
}

// ---------------------------------------------------------------------------
// MessagePumpEpoll (`DF_SYS_EPOLL_*` + `DF_SYS_EVENTFD`)
// ---------------------------------------------------------------------------

MessagePumpEpoll::~MessagePumpEpoll() {
    Shutdown();
}

bool MessagePumpEpoll::Init() {
    Shutdown();
    const df_ssize_t ep = df_syscall6(DF_SYS_EPOLL_CREATE, 0, 0, 0, 0, 0, 0);
    if (ep <= 0) return false;
    const df_ssize_t efd = df_syscall6(DF_SYS_EVENTFD, 0, DF_EFD_NONBLOCK, 0, 0, 0, 0);
    if (efd <= 0) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(ep), 0, 0, 0, 0, 0);
        return false;
    }
    df_epoll_event_abi_t ev{};
    ev.events = DF_EPOLLIN;
    ev.data = 0u;
    if (df_syscall6(
            DF_SYS_EPOLL_CTL,
            static_cast<uint64_t>(ep),
            static_cast<uint64_t>(DF_EPOLL_CTL_ADD),
            static_cast<uint64_t>(efd),
            reinterpret_cast<uint64_t>(&ev),
            0, 0
        ) != 0) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(efd), 0, 0, 0, 0, 0);
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(ep), 0, 0, 0, 0, 0);
        return false;
    }
    epoll_cap_ = static_cast<uint32_t>(ep);
    wakeup_efd_cap_ = static_cast<uint32_t>(efd);
    return true;
}

void MessagePumpEpoll::Shutdown() noexcept {
    entries_.clear();
    if (wakeup_efd_cap_ != 0u) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(wakeup_efd_cap_), 0, 0, 0, 0, 0);
        wakeup_efd_cap_ = 0u;
    }
    if (epoll_cap_ != 0u) {
        df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(epoll_cap_), 0, 0, 0, 0, 0);
        epoll_cap_ = 0u;
    }
}

bool MessagePumpEpoll::WatchCap(uint32_t cap_id, uint32_t epoll_events, Watcher* watcher) {
    if (epoll_cap_ == 0u || cap_id == 0u || !watcher) return false;
    df_epoll_event_abi_t ev{};
    ev.events = epoll_events;
    ev.data = static_cast<uint64_t>(cap_id);
    if (df_syscall6(
            DF_SYS_EPOLL_CTL,
            static_cast<uint64_t>(epoll_cap_),
            static_cast<uint64_t>(DF_EPOLL_CTL_ADD),
            static_cast<uint64_t>(cap_id),
            reinterpret_cast<uint64_t>(&ev),
            0, 0
        ) != 0) {
        return false;
    }
    entries_.push_back(Entry{cap_id, watcher});
    return true;
}

bool MessagePumpEpoll::UnwatchCap(uint32_t cap_id) {
    if (epoll_cap_ == 0u || cap_id == 0u) return false;
    df_syscall6(
        DF_SYS_EPOLL_CTL,
        static_cast<uint64_t>(epoll_cap_),
        static_cast<uint64_t>(DF_EPOLL_CTL_DEL),
        static_cast<uint64_t>(cap_id),
        0, 0, 0
    );
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].cap_id == cap_id) {
            entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }
    return true;
}

bool MessagePumpEpoll::ScheduleWork() {
    if (wakeup_efd_cap_ == 0u) return false;
    uint64_t one = 1u;
    return df_syscall6(
               DF_SYS_FS_WRITE,
               static_cast<uint64_t>(wakeup_efd_cap_),
               reinterpret_cast<uint64_t>(&one),
               sizeof(one),
               0, 0, 0
           ) == sizeof(one);
}

int MessagePumpEpoll::RunOnce(int timeout_ms) {
    if (epoll_cap_ == 0u) return -1;
    df_epoll_event_abi_t ready[32]{};
    const df_ssize_t n = df_syscall6(
        DF_SYS_EPOLL_WAIT,
        static_cast<uint64_t>(epoll_cap_),
        reinterpret_cast<uint64_t>(ready),
        32u,
        static_cast<uint64_t>(static_cast<int64_t>(timeout_ms)),
        0, 0
    );
    if (n <= 0) return static_cast<int>(n);

    int dispatched = 0;
    for (df_ssize_t i = 0; i < n; ++i) {
        if (ready[i].data == 0u) {
            uint64_t val = 0u;
            while (df_syscall6(
                       DF_SYS_FS_READ,
                       static_cast<uint64_t>(wakeup_efd_cap_),
                       reinterpret_cast<uint64_t>(&val),
                       sizeof(val),
                       0, 0, 0
                   ) == sizeof(val)) {
                wakeups_handled_++;
            }
            dispatched++;
            continue;
        }
        const uint32_t cid = static_cast<uint32_t>(ready[i].data);
        for (const auto& e : entries_) {
            if (e.cap_id == cid && e.watcher) {
                if ((ready[i].events & DF_EPOLLOUT) != 0u) {
                    e.watcher->OnCapWritable(cid);
                }
                if ((ready[i].events & (DF_EPOLLIN | DF_EPOLLERR | DF_EPOLLHUP)) != 0u) {
                    e.watcher->OnCapReadable(cid);
                }
                dispatched++;
                break;
            }
        }
    }
    return dispatched;
}

// ---------------------------------------------------------------------------
// Zero-fork `posix_spawn` (`DF_SYS_TASK_SPAWN_EX` 27) + `waitpid` (`14`)
// ---------------------------------------------------------------------------

bool SpawnChildProcess(const SpawnOptions& opts, int& out_pid) {
    if (opts.argv.empty()) return false;
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(opts.argv.size() + 1u);
    for (const auto& a : opts.argv) {
        argv_ptrs.push_back(const_cast<char*>(a.c_str()));
    }
    argv_ptrs.push_back(nullptr);

    std::vector<char*> env_ptrs;
    if (environ) {
        for (char** ep = environ; *ep != nullptr; ++ep) {
            env_ptrs.push_back(*ep);
        }
    }
    for (const auto& e : opts.extra_env) {
        env_ptrs.push_back(const_cast<char*>(e.c_str()));
    }
    env_ptrs.push_back(nullptr);

    pid_t pid = 0;
    const int rc = posix_spawn(
        &pid,
        argv_ptrs[0],
        nullptr,
        nullptr,
        argv_ptrs.data(),
        env_ptrs.data()
    );
    if (rc != 0 || pid <= 0) return false;
    out_pid = static_cast<int>(pid);
    return true;
}

bool WaitChildProcess(int pid, int& out_exit_code) {
    if (pid <= 0) return false;
    int status = 0;
    pid_t r = waitpid(static_cast<pid_t>(pid), &status, 0);
    if (r < 0) return false;
    if (WIFEXITED(status)) {
        out_exit_code = WEXITSTATUS(status);
        return true;
    }
    out_exit_code = -1;
    return true;
}

} // namespace df_ipc
