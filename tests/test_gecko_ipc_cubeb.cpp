/*
 * ports/firefox/tests/test_gecko_ipc_cubeb.cpp
 *
 * Comprehensive C++20/23 verification suite for Milestone M4-Gecko-IPC-Audio-Sandbox:
 *  - Dynamically linked against musl (`libc.so`), LLVM `libc++` (`libc++.so.1`),
 *    `libc++abi.so.1`, `libunwind.so.1`, Mozilla NSPR (`libnspr4.so`), and `/lib/ld-dino.so`.
 *  - Modes (selected via `argv[0]` or `--role=...`):
 *      1. Parent (`/bin/test_gecko_ipc_cubeb`):
 *         - Verifies uniform 16B `struct epoll_event` ABI + `libnspr4.so` runtime
 *         - Tests `MessagePumpEpoll` (`df_epoll` + `eventfd` wakeup, zero busy-spin)
 *         - Tests `musl` POSIX `socketpair` + `epoll_wait` + `SCM_RIGHTS` pipe transfer
 *         - Spawns `/apps/gecko-content/app` via zero-fork `posix_spawn` (`DF_SYS_TASK_SPAWN_EX`)
 *           over `AF_UNIX` `socketpair` (`114`), performs IPDL ping-pong + `SCM_RIGHTS` (`115/116`)
 *           shared 64 KiB VMO (`16/17/109`) frame transfer & verifies zero-copy mutation
 *         - Spawns `/apps/gecko-prompt/app` (zero-manifest) and verifies kernel `PendingConsentQueue`
 *           queues consent (`-EAGAIN`) and NEVER auto-approves
 *         - Exercises `cubeb_dinoforge` audio stream (`f32` stereo + `s16le` mono) with
 *           condvar-driven `pthread` worker wakeup & `audio-universal` PCM ring drain
 *      2. Content Child (`/apps/gecko-content/app` under `manifest.toml`):
 *         - Verifies least-privilege sandbox denies direct FS writes/reads outside sandbox,
 *           denies `AF_INET` network sockets, denies device DMA (`DF_SYS_VMO_PIN_DMA`)
 *         - Verifies inherited `AF_UNIX` IPC + `SCM_RIGHTS` shared VMO + W^X `VmoProtect` works
 *      3. Prompt Child (`/apps/gecko-prompt/app`, zero-manifest):
 *         - Verifies `DF_SYS_PERM_REQUEST` queues into `PendingConsentQueue` (`-EAGAIN`)
 *         - Verifies untrusted app cannot poll/self-approve (`DF_SYS_PERM_POLL_PENDING/DECIDE` -> `-EPERM`)
 */
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <dinoforge/abi.h>
#include <nspr/prenv.h>
#include <nspr/prinit.h>
#include <nspr/prinrval.h>

#include "cubeb_dinoforge.h"
#include "df_ipc_chromium.h"

namespace {

enum GeckoMsgType : uint32_t {
    MSG_INIT        = 1u,
    MSG_INIT_ACK    = 2u,
    MSG_SHARE_VMO   = 3u,
    MSG_VMO_ACK     = 4u,
    MSG_DONE        = 5u,
};

struct PendingConsentAbi {
    uint32_t req_id;
    uint32_t uid;
    uint32_t perm_kind;
    uint32_t app_id_len;
    uint32_t path_len;
    uint32_t _pad;
    uint64_t arg0;
    uint8_t  app_id[24];
    uint8_t  path_arg[32];
};
static_assert(sizeof(PendingConsentAbi) == 88, "PendingConsentAbi layout check");

class PumpProbeWatcher final : public df_ipc::MessagePumpEpoll::Watcher {
public:
    void OnCapReadable(uint32_t cap_id) override {
        last_readable_cap = cap_id;
        readable_events++;
    }
    void OnCapWritable(uint32_t cap_id) override {
        last_writable_cap = cap_id;
    }
    uint32_t last_readable_cap{0u};
    uint32_t last_writable_cap{0u};
    int      readable_events{0};
};

struct AudioToneGen {
    uint32_t         calls{0u};
    df_cubeb_state_t last_state{DF_CUBEB_STATE_STOPPED};
};

long tone_f32_cb(
    df_cubeb_stream_t* /*stream*/,
    void* user_ptr,
    const void* /*input*/,
    void* output,
    long nframes
) {
    auto* gen = static_cast<AudioToneGen*>(user_ptr);
    gen->calls++;
    auto* out = static_cast<float*>(output);
    for (long i = 0; i < nframes; ++i) {
        out[i * 2]      = 0.5f;
        out[i * 2 + 1]  = -0.5f;
    }
    return nframes;
}

long tone_s16_cb(
    df_cubeb_stream_t* /*stream*/,
    void* user_ptr,
    const void* /*input*/,
    void* output,
    long nframes
) {
    auto* gen = static_cast<AudioToneGen*>(user_ptr);
    gen->calls++;
    auto* out = static_cast<int16_t*>(output);
    for (long i = 0; i < nframes; ++i) {
        out[i] = 10000;
    }
    return nframes;
}

void audio_state_cb(df_cubeb_stream_t* /*stream*/, void* user_ptr, df_cubeb_state_t st) {
    auto* gen = static_cast<AudioToneGen*>(user_ptr);
    gen->last_state = st;
}

// ---------------------------------------------------------------------------
// Content Process Child (`/apps/gecko-content/app`)
// ---------------------------------------------------------------------------
int run_content_child() {
    std::printf("[gecko-content] Child PID=%d started\n", static_cast<int>(getpid()));
    std::fflush(stdout);

    // 1. Least-Privilege Sandbox Verification:
    //    (a) Direct FS writes/reads outside `apps/gecko-content/` MUST be denied!
    errno = 0;
    int fd_cfg = open("/config/gecko_escape.txt", O_WRONLY | O_CREAT, 0644);
    assert(fd_cfg < 0);

    int fd_bin = open("/bin/gecko_escape", O_WRONLY | O_CREAT, 0644);
    assert(fd_bin < 0);

    int fd_svc = open("/data/services/userd/accounts.db", O_RDONLY);
    assert(fd_svc < 0);

    //    (b) Direct network AF_INET socket MUST be denied (`allow_net = false`)!
    int net_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(net_fd < 0);

    //    (c) Direct device DMA pinning MUST be denied (`allow_devices = []`)!
    df_ipc::SharedVmo local_vmo;
    assert(df_ipc::SharedVmo::Create(4096u, local_vmo));
    const df_ssize_t dma_rc = df_syscall6(
        DF_SYS_VMO_PIN_DMA,
        static_cast<uint64_t>(local_vmo.cap()),
        1u /* device_id = 1 */,
        0, 0, 0, 0
    );
    assert(dma_rc < 0);

    //    (d) W^X enforcement: VmoProtect(W | X) MUST be rejected!
    const df_ssize_t wx_rc = df_syscall6(
        DF_SYS_VMO_PROTECT,
        reinterpret_cast<uint64_t>(local_vmo.data()),
        4096u,
        static_cast<uint64_t>(DF_PROT_W | DF_PROT_X),
        1ull,
        0, 0
    );
    assert(wx_rc == DF_ABI_ERR_PERM);
    local_vmo.Close();

    std::printf("[gecko-content] Sandbox checks PASSED (FS write, AF_INET, DMA, W^X all denied)\n");
    std::fflush(stdout);

    // 2. Connect over inherited AF_UNIX IPC channel (`DINOFORGE_IPC_CAP`)
    const char* cap_env = PR_GetEnv("DINOFORGE_IPC_CAP");
    assert(cap_env != nullptr && cap_env[0] != '\0');
    const uint32_t ipc_cap = static_cast<uint32_t>(std::strtoul(cap_env, nullptr, 10));
    assert(ipc_cap > 0u);

    df_ipc::IpdlChannel ch = df_ipc::IpdlChannel::FromCap(ipc_cap);
    df_ipc::IpdlPacket pkt;
    assert(ch.Recv(pkt, 5000));
    assert(pkt.header.msg_type == MSG_INIT);
    const std::string init_msg(pkt.payload.begin(), pkt.payload.end());
    assert(init_msg == "PContent::Hello");

    const std::string ack = "PContent::Ready:sandbox_ok=1";
    assert(ch.Send(MSG_INIT_ACK, 1, ack.data(), ack.size()));

    // 3. Receive shared VMO via SCM_RIGHTS (`DF_SYS_SOCKET_RECVMSG` 116)
    df_ipc::IpdlPacket vmo_pkt;
    assert(ch.Recv(vmo_pkt, 5000));
    assert(vmo_pkt.header.msg_type == MSG_SHARE_VMO);
    assert(vmo_pkt.caps.size() == 1u);

    df_ipc::SharedVmo shared_vmo;
    assert(df_ipc::SharedVmo::AdoptAndMap(vmo_pkt.caps[0], 65536u, false, shared_vmo));
    auto* bytes = static_cast<uint8_t*>(shared_vmo.data());
    assert(std::memcmp(bytes, "GECKO_VMO_FRAME_OK", 18) == 0);
    auto* pixels = reinterpret_cast<uint32_t*>(bytes + 64);
    assert(pixels[0] == 0xFF2080FFu);

    // Mutate shared VMO zero-copy so Parent sees the update directly in its own mapping!
    std::memcpy(bytes, "CONTENT_ACK_VMO_OK", 18);
    pixels[0] = 0xFF40C080u;
    pixels[1] = 0xFF123456u;

    // Verify FreezeReadOnly (`DF_SYS_VMO_PROTECT` PROT_R) succeeds on the child mapping
    assert(shared_vmo.FreezeReadOnly());

    const std::string vmo_ack = "VMO_FRAME_COMMITTED";
    assert(ch.Send(MSG_VMO_ACK, 1, vmo_ack.data(), vmo_ack.size()));

    // Wait for Parent to finish reading & unmapping before Child calls shared_vmo.Close(),
    // because df_sys_vmo_unmap immediately reclaims the physical frame if unmapped prematurely.
    df_ipc::IpdlPacket done_pkt;
    assert(ch.Recv(done_pkt, 5000));
    assert(done_pkt.header.msg_type == MSG_DONE);

    // Parent owns the primary VMO unmap (`vmo.Close()`); detach here so we do not double-unmap.
    shared_vmo.Detach();
    ch.Close();
    std::printf("[gecko-content] IPDL + SCM_RIGHTS VMO verified, exiting 0\n");
    std::fflush(stdout);
    return 0;
}

// ---------------------------------------------------------------------------
// Zero-Manifest Prompt Child (`/apps/gecko-prompt/app`)
// ---------------------------------------------------------------------------
int run_prompt_child() {
    std::printf("[gecko-prompt] Child PID=%d starting\n", getpid());
    std::fflush(stdout);
    const char app_id[] = "gecko-prompt";
    // Request network permission from kernel: InteractivePromptRequired
    // MUST queue in `PendingConsentQueue` and return `DF_ABI_ERR_AGAIN` (-11), NEVER auto-approve!
    const df_ssize_t rc = df_syscall6(
        DF_SYS_PERM_REQUEST,
        reinterpret_cast<uint64_t>(app_id),
        sizeof(app_id) - 1u,
        static_cast<uint64_t>(DF_PERM_NET),
        0, 0, 0
    );
    if (rc != DF_ABI_ERR_AGAIN) {
        std::printf("[gecko-prompt] ERR DF_SYS_PERM_REQUEST rc=%zd\n", rc);
        std::fflush(stdout);
        return 11;
    }

    // Untrusted app MUST NOT be allowed to poll or approve pending consent prompts!
    PendingConsentAbi pending{};
    const df_ssize_t poll_rc = df_syscall6(
        DF_SYS_PERM_POLL_PENDING,
        reinterpret_cast<uint64_t>(&pending),
        0, 0, 0, 0, 0
    );
    if (poll_rc != DF_ABI_ERR_PERM) {
        std::printf("[gecko-prompt] ERR DF_SYS_PERM_POLL_PENDING rc=%zd\n", poll_rc);
        std::fflush(stdout);
        return 12;
    }

    const df_ssize_t dec_rc = df_syscall6(DF_SYS_PERM_DECIDE, 1u, 1u, 0, 0, 0, 0);
    if (dec_rc != DF_ABI_ERR_PERM) {
        std::printf("[gecko-prompt] ERR DF_SYS_PERM_DECIDE rc=%zd\n", dec_rc);
        std::fflush(stdout);
        return 13;
    }

    std::printf("[gecko-prompt] PendingConsentQueue non-auto-approve verified (rc=%zd)\n", rc);
    std::fflush(stdout);

    if (const char* cap_env = std::getenv("DINOFORGE_IPC_CAP")) {
        const uint32_t cap = static_cast<uint32_t>(std::strtoul(cap_env, nullptr, 10));
        df_ipc::IpdlChannel ch = df_ipc::IpdlChannel::FromCap(cap);
        const char ok[] = "PROMPT_QUEUED";
        assert(ch.Send(MSG_DONE, 1, ok, sizeof(ok) - 1u));
        ch.Close();
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Host / Parent Driver (`/bin/test_gecko_ipc_cubeb`)
// ---------------------------------------------------------------------------
int run_parent_tests() {
    PR_Init(PR_USER_THREAD, PR_PRIORITY_NORMAL, 0);
    const PRIntervalTime t0 = PR_IntervalNow();
    assert(PR_MillisecondsToInterval(100) > 0);
    (void)t0;

    std::printf("[gecko-ipc-cubeb] Parent PID=%d starting (NSPR + libc++ + musl)\n",
                static_cast<int>(getpid()));
    std::fflush(stdout);

    // 1. Test MessagePumpEpoll (`df_epoll` + `eventfd` wakeup, zero busy-spin)
    {
        df_ipc::MessagePumpEpoll pump;
        assert(pump.Init());

        df_ipc::IpdlChannel sp_a, sp_b;
        assert(df_ipc::IpdlChannel::CreatePair(sp_a, sp_b, true));
        PumpProbeWatcher watcher;
        assert(pump.WatchCap(sp_a.cap(), DF_EPOLLIN, &watcher));

        std::thread waker([&]() {
            assert(pump.ScheduleWork());
            const char ping[] = "PUMP_PING";
            assert(sp_b.Send(99u, 0, ping, sizeof(ping) - 1u));
        });

        int total_events = 0;
        for (int iter = 0; iter < 10 && (watcher.readable_events == 0 || pump.WakeupsHandled() == 0); ++iter) {
            int n = pump.RunOnce(1000);
            if (n > 0) total_events += n;
        }
        waker.join();
        assert(total_events >= 1);
        assert(pump.WakeupsHandled() >= 1u);
        assert(watcher.readable_events >= 1);
        assert(watcher.last_readable_cap == sp_a.cap());

        df_ipc::IpdlPacket pkt;
        assert(sp_a.Recv(pkt, 1000));
        assert(pkt.header.msg_type == 99u);
        assert(std::string(pkt.payload.begin(), pkt.payload.end()) == "PUMP_PING");
        assert(pump.UnwatchCap(sp_a.cap()));
    }
    std::printf("[gecko-ipc-cubeb] 1/5 MessagePumpEpoll (df_epoll + eventfd) PASSED\n");
    std::fflush(stdout);

    // 2. Test musl POSIX socketpair + epoll_wait + sendmsg/recvmsg SCM_RIGHTS (pipe fd)
    {
        int sv[2] = {-1, -1};
        assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, sv) == 0);
        int pfd[2] = {-1, -1};
        assert(pipe(pfd) == 0);
        const char pipe_msg[] = "POSIX_SCM_PIPE";
        assert(write(pfd[1], pipe_msg, sizeof(pipe_msg) - 1u) == static_cast<ssize_t>(sizeof(pipe_msg) - 1u));

        char ctrl_buf[CMSG_SPACE(sizeof(int))] = {};
        char data_byte = 'F';
        struct iovec iov{};
        iov.iov_base = &data_byte;
        iov.iov_len = 1u;
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = ctrl_buf;
        msg.msg_controllen = sizeof(ctrl_buf);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &pfd[0], sizeof(int));
        assert(sendmsg(sv[0], &msg, 0) == 1);
        close(pfd[0]);
        close(pfd[1]);

        int ep = epoll_create1(EPOLL_CLOEXEC);
        assert(ep >= 0);
        struct epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = sv[1];
        assert(epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &ev) == 0);
        struct epoll_event ready{};
        assert(epoll_wait(ep, &ready, 1, 1000) == 1);
        assert((ready.events & EPOLLIN) != 0u);
        close(ep);

        char rx_byte = 0;
        char rx_ctrl[CMSG_SPACE(sizeof(int))] = {};
        struct iovec riov{};
        riov.iov_base = &rx_byte;
        riov.iov_len = 1u;
        struct msghdr rmsg{};
        rmsg.msg_iov = &riov;
        rmsg.msg_iovlen = 1;
        rmsg.msg_control = rx_ctrl;
        rmsg.msg_controllen = sizeof(rx_ctrl);
        assert(recvmsg(sv[1], &rmsg, 0) == 1);
        assert(rx_byte == 'F');
        struct cmsghdr* rcmsg = CMSG_FIRSTHDR(&rmsg);
        assert(rcmsg != nullptr && rcmsg->cmsg_type == SCM_RIGHTS);
        int recv_fd = -1;
        std::memcpy(&recv_fd, CMSG_DATA(rcmsg), sizeof(int));
        assert(recv_fd >= 0);
        char pbuf[32] = {};
        assert(read(recv_fd, pbuf, sizeof(pbuf)) == static_cast<ssize_t>(sizeof(pipe_msg) - 1u));
        assert(std::strcmp(pbuf, "POSIX_SCM_PIPE") == 0);
        close(recv_fd);
        close(sv[0]);
        close(sv[1]);

        // Verify ReadOnlyCopy(ro_out != this) VMO semantics (`XPCSelfHostedShmem::InitFromParent` pattern):
        // anchor_va + primary mem both map the same VMO; unmapping anchor_va when producing O_RDONLY
        // backing must leave the parent's primary mapping intact and readable (`mMem->memory() != nullptr`).
        const df_ssize_t shm_cap = df_syscall6(DF_SYS_VMO_CREATE, 4096u, 0, 0, 0, 0, 0);
        assert(shm_cap > 0);
        const df_ssize_t anchor_va = df_syscall6(DF_SYS_VMO_MAP, static_cast<uint64_t>(shm_cap), 0, 0, 0, 0, 0);
        assert(anchor_va > 0);
        const df_ssize_t primary_va = df_syscall6(DF_SYS_VMO_MAP, static_cast<uint64_t>(shm_cap), 0, 0, 0, 0, 0);
        assert(primary_va > 0);
        auto* primary_ptr = reinterpret_cast<volatile char*>(static_cast<uintptr_t>(primary_va));
        const char shmem_tag[] = "XPC_SELF_HOSTED_SHMEM_RETAINED_OK";
        for (size_t i = 0; i < sizeof(shmem_tag); ++i) {
            primary_ptr[i] = shmem_tag[i];
        }

        mkdir("/tmp", 0777);
        const char ro_path[] = "/tmp/.df-shm-rocpy-test";
        int rw_fd = open(ro_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        assert(rw_fd >= 0);
        assert(write(rw_fd, const_cast<const char*>(reinterpret_cast<const volatile char*>(primary_ptr)), sizeof(shmem_tag))
               == static_cast<ssize_t>(sizeof(shmem_tag)));
        close(rw_fd);

        // Anchor VMO unmap (simulating `vmo.reset()` inside `ReadOnlyCopy(&roCopy)`)
        assert(df_syscall6(DF_SYS_VMO_UNMAP, static_cast<uint64_t>(anchor_va), 4096u, 0, 0, 0, 0) == 0);
        // Primary mapping MUST remain valid and readable!
        assert(std::memcmp(const_cast<const char*>(reinterpret_cast<const volatile char*>(primary_ptr)),
                           shmem_tag, sizeof(shmem_tag)) == 0);

        int ro_fd = open(ro_path, O_RDONLY | O_CLOEXEC);
        assert(ro_fd >= 0);
        void* ro_map = mmap(nullptr, 4096u, PROT_READ, MAP_SHARED, ro_fd, 0);
        assert(ro_map != MAP_FAILED && ro_map != nullptr);
        assert(std::memcmp(ro_map, shmem_tag, sizeof(shmem_tag)) == 0);
        assert(munmap(ro_map, 4096u) == 0);
        close(ro_fd);
        unlink(ro_path);

        assert(df_syscall6(DF_SYS_VMO_UNMAP, static_cast<uint64_t>(primary_va), 4096u, 0, 0, 0, 0) == 0);
        assert(df_syscall6(DF_SYS_FS_CLOSE, static_cast<uint64_t>(shm_cap), 0, 0, 0, 0, 0) == 0);
    }
    std::printf("[gecko-ipc-cubeb] 2/5 musl POSIX epoll + socketpair + SCM_RIGHTS PASSED\n");
    std::fflush(stdout);

    int content_pid = 0;
    int prompt_pid = 0;
    df_ipc::IpdlChannel parent_ch, child_ch;

    // 3. Multi-process IPDL (TaskSpawnEx + AF_UNIX socketpair + SCM_RIGHTS Shared VMO + Content Sandbox)
    {
        assert(df_ipc::IpdlChannel::CreatePair(parent_ch, child_ch, true));

        df_ipc::SpawnOptions opts;
        opts.argv = {"/apps/gecko-content/app", "--role=content"};
        opts.extra_env = {std::string("DINOFORGE_IPC_CAP=") + std::to_string(child_ch.cap())};

        assert(df_ipc::SpawnChildProcess(opts, content_pid));
        assert(content_pid > 0);

        const std::string hello = "PContent::Hello";
        assert(parent_ch.Send(MSG_INIT, 1, hello.data(), hello.size()));

        df_ipc::IpdlPacket ack_pkt;
        assert(parent_ch.Recv(ack_pkt, 5000));
        assert(ack_pkt.header.msg_type == MSG_INIT_ACK);
        assert(std::string(ack_pkt.payload.begin(), ack_pkt.payload.end()) == "PContent::Ready:sandbox_ok=1");

        // Create 64 KiB VMO, populate frame header + BGRA8 pixel, send via SCM_RIGHTS
        df_ipc::SharedVmo vmo;
        assert(df_ipc::SharedVmo::Create(65536u, vmo));
        auto* vbytes = static_cast<uint8_t*>(vmo.data());
        std::memcpy(vbytes, "GECKO_VMO_FRAME_OK", 18);
        auto* vpix = reinterpret_cast<uint32_t*>(vbytes + 64);
        vpix[0] = 0xFF2080FFu;

        const uint32_t vmo_cap = vmo.cap();
        const std::string vmo_desc = "FRAME_VMO_64K";
        assert(parent_ch.Send(MSG_SHARE_VMO, 1, vmo_desc.data(), vmo_desc.size(), &vmo_cap, 1u));

        df_ipc::IpdlPacket vmo_ack;
        assert(parent_ch.Recv(vmo_ack, 5000));
        assert(vmo_ack.header.msg_type == MSG_VMO_ACK);
        assert(std::string(vmo_ack.payload.begin(), vmo_ack.payload.end()) == "VMO_FRAME_COMMITTED");

        // Verify zero-copy shared memory mutation from Content child!
        assert(std::memcmp(vbytes, "CONTENT_ACK_VMO_OK", 18) == 0);
        assert(vpix[0] == 0xFF40C080u);
        assert(vpix[1] == 0xFF123456u);

        vmo.Close();
        const char done_msg[] = "DONE";
        assert(parent_ch.Send(MSG_DONE, 2, done_msg, sizeof(done_msg) - 1));
    }
    std::printf("[gecko-ipc-cubeb] 3/5 Multi-Process IPDL + SCM_RIGHTS VMO + Content Sandbox PASSED\n");
    std::fflush(stdout);

    // 4. PendingConsentQueue Non-Auto-Approve Verification (`/apps/gecko-prompt/app`)
    {
        df_ipc::IpdlChannel p_parent, p_child;
        assert(df_ipc::IpdlChannel::CreatePair(p_parent, p_child, true));

        df_ipc::SpawnOptions opts;
        opts.argv = {"/apps/gecko-prompt/app", "--role=prompt"};
        opts.extra_env = {std::string("DINOFORGE_IPC_CAP=") + std::to_string(p_child.cap())};
        assert(df_ipc::SpawnChildProcess(opts, prompt_pid));

        df_ipc::IpdlPacket done_pkt;
        assert(p_parent.Recv(done_pkt, 5000));
        assert(done_pkt.header.msg_type == MSG_DONE);

        PendingConsentAbi pending{};
        const df_ssize_t has_pending = df_syscall6(
            DF_SYS_PERM_POLL_PENDING,
            reinterpret_cast<uint64_t>(&pending),
            0, 0, 0, 0, 0
        );
        assert(has_pending == 1);
        assert(pending.req_id > 0u);
        assert(pending.perm_kind == DF_PERM_NET);
        assert(pending.app_id_len == 12u);
        assert(std::memcmp(pending.app_id, "gecko-prompt", 12) == 0);

        // Explicitly deny to leave PendingConsentQueue clean (never auto-approve!)
        const df_ssize_t deny_rc = df_syscall6(
            DF_SYS_PERM_DECIDE,
            static_cast<uint64_t>(pending.req_id),
            0u /* deny */,
            0, 0, 0, 0
        );
        assert(deny_rc == 0);
        p_child.Close();
        p_parent.Close();
    }
    std::printf("[gecko-ipc-cubeb] 4/5 PendingConsentQueue Non-Auto-Approve PASSED\n");
    std::fflush(stdout);

    // 5. cubeb_dinoforge Audio Stream + Condvar pthread Worker + audio-universal Ring Verification
    {
        df_cubeb_context_t* actx = nullptr;
        assert(df_cubeb_init(&actx, "gecko-ipc-cubeb") == 0 && actx != nullptr);
        assert(std::strcmp(df_cubeb_get_backend_id(actx), "dinoforge-audio-universal") == 0);

        uint32_t pref_rate = 0u;
        assert(df_cubeb_get_preferred_sample_rate(actx, &pref_rate) == 0 && pref_rate == 48000u);

        df_cubeb_stream_params_t f32_params{DF_CUBEB_SAMPLE_FLOAT32, 48000u, 2u};
        uint32_t min_lat = 0u;
        assert(df_cubeb_get_min_latency(actx, &f32_params, &min_lat) == 0 && min_lat == 256u);

        AudioToneGen f32_gen{};
        df_cubeb_stream_t* f32_stream = nullptr;
        assert(df_cubeb_stream_init(
            actx, &f32_stream, "gecko-webaudio", &f32_params, 256u,
            tone_f32_cb, audio_state_cb, &f32_gen
        ) == 0);
        assert(df_cubeb_stream_set_volume(f32_stream, 0.5f) == 0);
        assert(df_cubeb_stream_enable_worker(f32_stream, 1) == 0);
        assert(df_cubeb_stream_start(f32_stream) == 0);
        assert(f32_gen.last_state == DF_CUBEB_STATE_STARTED);

        // Wait via short yield/nanosleep for condvar worker to fill 256 stereo f32 frames
        for (int w = 0; w < 200; ++w) {
            if (df_cubeb_stream_worker_wakeups(f32_stream) >= 1u &&
                df_cubeb_stream_ring_available_bytes(f32_stream) >= 256u * 2u * sizeof(float)) {
                break;
            }
            struct timespec ts{0, 2000000L};
            nanosleep(&ts, nullptr);
        }
        assert(df_cubeb_stream_worker_wakeups(f32_stream) >= 1u);
        assert(df_cubeb_stream_ring_available_bytes(f32_stream) >= 256u * 2u * sizeof(float));

        df_audio_universal_config_t aucfg{};
        assert(df_cubeb_stream_get_audio_universal_config(f32_stream, &aucfg) == 0);
        assert(aucfg.sample_rate_hz == 48000u);
        assert(aucfg.channels == 2u);
        assert(aucfg.pcm_format_tag == 3u); /* PcmFormat::F32Le */

        std::vector<float> f32_out(512, 0.0f);
        assert(df_cubeb_stream_drain_ring(f32_stream, f32_out.data(), f32_out.size() * sizeof(float))
               == 512u * sizeof(float));
        assert(std::fabs(f32_out[0] - 0.25f) < 1e-5f);
        assert(std::fabs(f32_out[1] + 0.25f) < 1e-5f);

        assert(df_cubeb_stream_stop(f32_stream) == 0);
        df_cubeb_stream_destroy(f32_stream);

        // S16LE mono stream verification
        df_cubeb_stream_params_t s16_params{DF_CUBEB_SAMPLE_S16LE, 48000u, 1u};
        AudioToneGen s16_gen{};
        df_cubeb_stream_t* s16_stream = nullptr;
        assert(df_cubeb_stream_init(
            actx, &s16_stream, "gecko-media-s16", &s16_params, 256u,
            tone_s16_cb, audio_state_cb, &s16_gen
        ) == 0);
        assert(df_cubeb_stream_start(s16_stream) == 0);
        assert(df_cubeb_stream_set_volume(s16_stream, 0.5f) == 0);
        assert(df_cubeb_stream_pump(s16_stream, 128) == 128);
        std::vector<int16_t> s16_out(128, 0);
        assert(df_cubeb_stream_drain_ring(s16_stream, s16_out.data(), s16_out.size() * sizeof(int16_t))
               == 128u * sizeof(int16_t));
        assert(s16_out[0] == 5000);
        df_cubeb_stream_destroy(s16_stream);
        df_cubeb_destroy(actx);
    }
    std::printf("[gecko-ipc-cubeb] 5/5 cubeb_dinoforge Audio-Universal PCM + Worker PASSED\n");

    int content_rc = -1;
    int prompt_rc = -1;
    assert(df_ipc::WaitChildProcess(content_pid, content_rc));
    assert(content_rc == 0);
    assert(df_ipc::WaitChildProcess(prompt_pid, prompt_rc));
    assert(prompt_rc == 0);
    child_ch.Close();
    parent_ch.Close();

    std::printf("GECKO_IPC_CUBEB_SANDBOX_VERIFIED\n");
    std::fflush(stdout);

    PR_Cleanup();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--role=content") == 0) {
            return run_content_child();
        }
        if (std::strcmp(argv[i], "--role=prompt") == 0) {
            return run_prompt_child();
        }
    }
    if (argc > 0 && argv[0]) {
        if (std::strstr(argv[0], "gecko-content") != nullptr) {
            return run_content_child();
        }
        if (std::strstr(argv[0], "gecko-prompt") != nullptr) {
            return run_prompt_child();
        }
    }
    return run_parent_tests();
}
