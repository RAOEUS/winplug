// Wire protocol + shared memory layout between the native shim and the Wine host.
//
//  control socket : shim -> host request/response (Msg + payload), main-thread stuff
//  notify socket  : host -> shim one-way Msg (automation, resize, latency)
//  shm            : audio buffers, MIDI, transport and the parameter cache, synced with two futexes
#pragma once
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <linux/futex.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "vst2.h"

enum : uint32_t {
    OP_INFO = 1, OP_SHM, OP_ACTIVATE, OP_DEACTIVATE, OP_PARAM_NAME, OP_PARAM_TEXT, OP_PARAM_LABEL,
    OP_GET_STATE, OP_SET_STATE, OP_EDIT_OPEN, OP_EDIT_CLOSE, OP_QUIT,
    N_AUTOMATE = 100, N_BEGIN_EDIT, N_END_EDIT, N_RESIZE, N_LATENCY, N_UPDATE_DISPLAY,
};

struct Msg { uint32_t op; int32_t a, b; float f; uint32_t len; };

enum { F_SYNTH = 1, F_EDITOR = 2, F_MIDI_IN = 4 };
struct Info {
    char name[64], vendor[64];
    int32_t uid, version, num_in, num_out, num_params, latency, flags;
};

constexpr int MAX_BLOCK = 8192; // bigger host blocks are processed in chunks
constexpr int MAX_EV = 1024;
// ponytail: 3-byte MIDI only, no sysex. Add a var-length event if a hardware editor plugin needs it.
struct MidiEv { int32_t frame; uint8_t data[4]; };

enum { DIRTY_RT = 1, DIRTY_UI = 2 }; // per-parameter: needs applying on the audio thread / UI thread

struct Shm {
    std::atomic<uint32_t> req, ack; // futex words: shim bumps req, host answers ack = req
    std::atomic<uint32_t> dirty_rt, dirty_ui; // "some dirty[] flag is set", saves scanning every block
    int32_t sched_policy, sched_prio; // the DAW audio thread's scheduling, mirrored by the host
    int32_t nframes;
    VstTimeInfo time;
    int32_t n_in, n_out;
    MidiEv ev_in[MAX_EV], ev_out[MAX_EV];
    // followed by: atomic<float> params[np]; atomic<uint8_t> dirty[np] (padded); float audio[(in+out)*MAX_BLOCK]
    std::atomic<float>* params() { return (std::atomic<float>*)(this + 1); }
    std::atomic<uint8_t>* dirty(int np) { return (std::atomic<uint8_t>*)(params() + np); }
    float* audio(int np, int ch) { return (float*)(params() + np) + (np + 3) / 4 + (size_t)ch * MAX_BLOCK; }
};
inline size_t shm_size(const Info& i) {
    return sizeof(Shm) + (size_t)i.num_params * 4 + ((i.num_params + 3) / 4) * 4
         + (size_t)(i.num_in + i.num_out) * MAX_BLOCK * sizeof(float);
}

inline long futex_wait(std::atomic<uint32_t>* a, uint32_t v, const timespec* ts = nullptr) {
    return syscall(SYS_futex, a, FUTEX_WAIT, v, ts, nullptr, 0);
}
inline long futex_wake(std::atomic<uint32_t>* a) { return syscall(SYS_futex, a, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0); }

inline bool read_all(int fd, void* p, size_t n) {
    for (char* c = (char*)p; n;) {
        ssize_t r = recv(fd, c, n, 0);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return false; }
        c += r; n -= r;
    }
    return true;
}
inline bool write_all(int fd, const void* p, size_t n) {
    for (const char* c = (const char*)p; n;) {
        ssize_t r = send(fd, c, n, MSG_NOSIGNAL); // NOSIGNAL: a dead peer must not SIGPIPE the DAW
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return false; }
        c += r; n -= r;
    }
    return true;
}
inline bool send_msg(int fd, Msg m, const void* payload = nullptr, size_t len = 0) {
    m.len = (uint32_t)len;
    return write_all(fd, &m, sizeof m) && (!len || write_all(fd, payload, len));
}
inline bool recv_msg(int fd, Msg& m, std::vector<uint8_t>& payload) {
    if (!read_all(fd, &m, sizeof m) || m.len > (1u << 30)) return false;
    payload.resize(m.len);
    return !m.len || read_all(fd, payload.data(), m.len);
}

// One byte + a file descriptor (SCM_RIGHTS).
inline bool send_fd(int sock, int fd) {
    char b = 0, ctl[CMSG_SPACE(sizeof(int))] = {};
    iovec io{&b, 1};
    msghdr mh{};
    mh.msg_iov = &io; mh.msg_iovlen = 1; mh.msg_control = ctl; mh.msg_controllen = sizeof ctl;
    cmsghdr* c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return sendmsg(sock, &mh, MSG_NOSIGNAL) == 1;
}
inline int recv_fd(int sock) {
    char b, ctl[CMSG_SPACE(sizeof(int))] = {};
    iovec io{&b, 1};
    msghdr mh{};
    mh.msg_iov = &io; mh.msg_iovlen = 1; mh.msg_control = ctl; mh.msg_controllen = sizeof ctl;
    if (recvmsg(sock, &mh, 0) != 1) return -1;
    cmsghdr* c = CMSG_FIRSTHDR(&mh);
    if (!c || c->cmsg_type != SCM_RIGHTS) return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}
