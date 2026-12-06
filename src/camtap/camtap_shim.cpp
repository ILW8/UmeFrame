// libfht_camtap.so: LD_PRELOAD shim that lets our daemon see XRService's camera frames without copying them.
//
// Safety rules (do not break these):
//  - Inert in every process except XRService (checked once, at load).
//  - Never changes what XRService sees: the real ioctl() runs first, its return value and errno are passed back
//    untouched, and the arguments are only read.
//  - Does nothing unless our daemon is listening on /run/user/<uid>/fht-camtap.sock (reconnect attempts are
//    rate-limited to one per second). All sends are non-blocking; if the daemon is slow, notices are dropped.
//  - The only extra calls it makes are VIDIOC_QUERYBUF / VIDIOC_EXPBUF (read-only queries that export a buffer
//    as a dma-buf), once per buffer per connection.
//  - FHT_CAMTAP=0 in the environment disables it completely.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <mutex>
#include <new>

#include "camtap/camtap_protocol.h"

using namespace fht::camtap;

namespace {

using ioctl_fn = int (*)(int, unsigned long, ...);
ioctl_fn real_ioctl = nullptr;
bool active = false;  // true only inside XRService

constexpr int kMaxBufs = 32;

struct BufInfo {
    int dmabuf_fd[kMaxPlanes] = {-1, -1, -1, -1};  // DMABUF memory: dup of the fd XRService queued
    uint32_t length[kMaxPlanes] = {};
    uint32_t data_offset[kMaxPlanes] = {};
    uint32_t sent_generation = 0;
};

struct FdInfo {
    uint32_t node = 0;
    uint32_t memory = 0;   // V4L2_MEMORY_*
    uint32_t width = 0, height = 0, pixfmt = 0, num_planes = 1;
    uint32_t bytesperline[kMaxPlanes] = {};
    BufInfo bufs[kMaxBufs];
};

// Per fd: is it a video node, and for video nodes what we know about it. Any fd number: XRService keeps over a
// thousand fds open, and switching passthrough modes reopens its cameras higher each time; a fixed table of 1024 lost
// every camera that ended up above it (2026-12-06: no hands in color passthrough, 1219 fds, cameras at 1112-1134).
struct Slot {
    int8_t is_video = -1;  // -1 unknown, 0 no, 1 yes
    FdInfo* info = nullptr;  // video nodes only
};
constexpr int kMaxFd = 1 << 20;  // past any open-file limit XRService runs with (524288)

std::mutex g_mutex;
Slot* g_slots = nullptr;  // grown on demand with realloc (no exceptions to throw inside XRService)
int g_nslots = 0;
int g_sock = -1;
uint32_t g_generation = 1;     // bumps on every new connection, so buffers get re-sent
time_t g_last_try = 0;

bool is_mplane(uint32_t type) {
    return type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
}

__attribute__((constructor)) void init() {
    real_ioctl = reinterpret_cast<ioctl_fn>(dlsym(RTLD_NEXT, "ioctl"));
    const char* env = getenv("FHT_CAMTAP");
    if (env && env[0] == '0') return;
    char comm[32] = {};
    int f = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (f >= 0) {
        ssize_t n = read(f, comm, sizeof(comm) - 1);
        close(f);
        if (n > 0 && comm[n - 1] == '\n') comm[n - 1] = 0;
    }
    active = strcmp(comm, "XRService") == 0;
    if (active) {
        // Marker so users/tools can confirm the shim is loaded: /run/user/<uid>/fht-camtap.loaded = "<pid>"
        char path[96], pid[32];
        snprintf(path, sizeof(path), "/run/user/%u/fht-camtap.loaded", (unsigned)getuid());
        int m = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (m >= 0) {
            int n = snprintf(pid, sizeof(pid), "%d\n", (int)getpid());
            if (write(m, pid, n) < 0) {}
            close(m);
        }
    }
}

void forget_buffers(FdInfo& i);

Slot* slot_for(int fd) {
    if (fd < 0 || fd >= kMaxFd) return nullptr;
    if (fd >= g_nslots) {
        int n = g_nslots ? g_nslots : 1024;
        while (n <= fd) n *= 2;
        if (n > kMaxFd) n = kMaxFd;
        auto* p = static_cast<Slot*>(realloc(g_slots, sizeof(Slot) * static_cast<size_t>(n)));
        if (!p) return nullptr;
        for (int k = g_nslots; k < n; ++k) new (&p[k]) Slot{};
        g_slots = p;
        g_nslots = n;
    }
    return &g_slots[fd];
}

FdInfo* info_for(int fd) {
    Slot* s = slot_for(fd);
    if (!s) return nullptr;
    if (s->is_video < 0) {
        char link[64], target[128] = {};
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        unsigned node = 0;
        bool video = n > 0 && sscanf(target, "/dev/video%u", &node) == 1;
        if (video && !s->info) s->info = new (std::nothrow) FdInfo;
        if (!video && s->info) {  // the fd number now belongs to something else
            forget_buffers(*s->info);
            delete s->info;
            s->info = nullptr;
        }
        if (video && !s->info) return nullptr;  // out of memory: try again on the next call
        s->is_video = video ? 1 : 0;
        if (s->info) s->info->node = node;
    }
    return s->is_video == 1 ? s->info : nullptr;
}

void forget_buffers(FdInfo& i) {
    for (auto& b : i.bufs) {
        for (int& d : b.dmabuf_fd)
            if (d >= 0) { close(d); d = -1; }
        b = BufInfo{};
    }
}

bool ensure_connected() {
    if (g_sock >= 0) return true;
    time_t now = time(nullptr);
    if (now == g_last_try) return false;
    g_last_try = now;
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    socket_path(addr.sun_path, sizeof(addr.sun_path));
    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(s);
        return false;
    }
    g_sock = s;
    ++g_generation;
    return true;
}

bool send_msg(const void* msg, size_t len, const int* fds, int nfds) {
    iovec iov{const_cast<void*>(msg), len};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * kMaxPlanes)];
    if (nfds > 0) {
        mh.msg_control = ctrl;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
        cmsghdr* c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
    }
    if (sendmsg(g_sock, &mh, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0) return true;
    if (errno != EAGAIN && errno != EWOULDBLOCK) {  // daemon gone
        close(g_sock);
        g_sock = -1;
    }
    return false;
}

// Make sure the daemon has this buffer's dma-buf(s). Returns false if it couldn't be sent.
bool send_buffer(int fd, FdInfo& i, uint32_t type, uint32_t index) {
    BufInfo& b = i.bufs[index];
    if (b.sent_generation == g_generation) return true;
    BufferMsg m{};
    m.magic = kMagic;
    m.type = kBuffer;
    m.node = i.node;
    m.index = index;
    m.num_planes = i.num_planes;
    m.width = i.width;
    m.height = i.height;
    m.pixelformat = i.pixfmt;
    int fds[kMaxPlanes] = {-1, -1, -1, -1};
    int owned[kMaxPlanes] = {-1, -1, -1, -1};
    uint32_t np = is_mplane(type) ? i.num_planes : 1;
    if (np > kMaxPlanes) np = kMaxPlanes;

    if (i.memory == V4L2_MEMORY_MMAP) {
        v4l2_plane qp[VIDEO_MAX_PLANES] = {};
        v4l2_buffer qb{};
        qb.type = type;
        qb.memory = V4L2_MEMORY_MMAP;
        qb.index = index;
        if (is_mplane(type)) { qb.m.planes = qp; qb.length = VIDEO_MAX_PLANES; }
        if (real_ioctl(fd, VIDIOC_QUERYBUF, &qb) != 0) return false;
        for (uint32_t p = 0; p < np; ++p) {
            v4l2_exportbuffer ex{};
            ex.type = type;
            ex.index = index;
            ex.plane = p;
            ex.flags = O_RDONLY | O_CLOEXEC;
            if (real_ioctl(fd, VIDIOC_EXPBUF, &ex) != 0) break;
            fds[p] = owned[p] = ex.fd;
            m.length[p] = is_mplane(type) ? qp[p].length : qb.length;
            m.data_offset[p] = is_mplane(type) ? qp[p].data_offset : 0;
        }
    } else if (i.memory == V4L2_MEMORY_DMABUF) {
        for (uint32_t p = 0; p < np; ++p) {
            fds[p] = b.dmabuf_fd[p];
            m.length[p] = b.length[p];
            m.data_offset[p] = b.data_offset[p];
        }
    }
    int n = 0;
    while (n < (int)np && fds[n] >= 0) ++n;
    for (uint32_t p = 0; p < kMaxPlanes; ++p) m.bytesperline[p] = i.bytesperline[p];
    m.num_planes = n;
    bool ok = n > 0 && send_msg(&m, sizeof(m), fds, n);
    for (int d : owned)
        if (d >= 0) close(d);  // the daemon has its own copy now
    if (ok) b.sent_generation = g_generation;
    return ok;
}

void after_ioctl(int fd, unsigned long req, void* arg) {
    switch (req) {
        case VIDIOC_S_FMT:
        case VIDIOC_G_FMT:
        case VIDIOC_REQBUFS:
        case VIDIOC_QBUF:
        case VIDIOC_DQBUF:
        case VIDIOC_STREAMOFF:
            break;
        default:
            return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    // Format / buffer setup happens when an fd is (re)opened, so re-check what the fd points to then:
    // fd numbers get reused after close().
    if (req == VIDIOC_S_FMT || req == VIDIOC_REQBUFS)
        if (Slot* s = slot_for(fd)) s->is_video = -1;
    FdInfo* i = info_for(fd);
    if (!i || !arg) return;

    if (req == VIDIOC_S_FMT || req == VIDIOC_G_FMT) {
        auto* f = static_cast<v4l2_format*>(arg);
        if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
            i->width = f->fmt.pix_mp.width;
            i->height = f->fmt.pix_mp.height;
            i->pixfmt = f->fmt.pix_mp.pixelformat;
            i->num_planes = f->fmt.pix_mp.num_planes ? f->fmt.pix_mp.num_planes : 1;
            for (uint32_t p = 0; p < kMaxPlanes && p < VIDEO_MAX_PLANES; ++p)
                i->bytesperline[p] = f->fmt.pix_mp.plane_fmt[p].bytesperline;
        } else if (f->type == V4L2_BUF_TYPE_VIDEO_CAPTURE) {
            i->width = f->fmt.pix.width;
            i->height = f->fmt.pix.height;
            i->pixfmt = f->fmt.pix.pixelformat;
            i->num_planes = 1;
            i->bytesperline[0] = f->fmt.pix.bytesperline;
        }
        return;
    }
    if (req == VIDIOC_REQBUFS) {
        i->memory = static_cast<v4l2_requestbuffers*>(arg)->memory;
        forget_buffers(*i);
        return;
    }
    if (req == VIDIOC_STREAMOFF) {
        forget_buffers(*i);
        return;
    }
    auto* b = static_cast<v4l2_buffer*>(arg);
    if (b->index >= kMaxBufs) return;
    bool mp = is_mplane(b->type);
    if (req == VIDIOC_QBUF) {
        if (b->memory != V4L2_MEMORY_DMABUF) return;
        BufInfo& bi = i->bufs[b->index];
        uint32_t np = mp ? b->length : 1;
        for (uint32_t p = 0; p < np && p < kMaxPlanes; ++p) {
            int src = mp ? b->m.planes[p].m.fd : b->m.fd;
            if (bi.dmabuf_fd[p] >= 0) {
                // Same buffer re-queued: keep our dup if it still refers to the same dma-buf.
                continue;
            }
            bi.dmabuf_fd[p] = fcntl(src, F_DUPFD_CLOEXEC, 0);
            bi.length[p] = mp ? b->m.planes[p].length : b->length;
            bi.data_offset[p] = mp ? b->m.planes[p].data_offset : 0;
        }
        return;
    }
    // VIDIOC_DQBUF: a frame is ready in buffer b->index.
    if (!ensure_connected()) return;
    if (!send_buffer(fd, *i, b->type, b->index)) return;
    FrameMsg fm{};
    fm.magic = kMagic;
    fm.type = kFrame;
    fm.node = i->node;
    fm.index = b->index;
    fm.sequence = b->sequence;
    fm.timestamp_ns = (int64_t)b->timestamp.tv_sec * 1000000000LL + (int64_t)b->timestamp.tv_usec * 1000LL;
    if (mp) {
        for (uint32_t p = 0; p < b->length && p < kMaxPlanes; ++p) fm.bytesused[p] = b->m.planes[p].bytesused;
    } else {
        fm.bytesused[0] = b->bytesused;
    }
    send_msg(&fm, sizeof(fm), nullptr, 0);
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    void* arg = va_arg(ap, void*);
    va_end(ap);
    if (!real_ioctl) real_ioctl = reinterpret_cast<ioctl_fn>(dlsym(RTLD_NEXT, "ioctl"));
    int ret = real_ioctl(fd, req, arg);
    if (active && ret == 0) {
        int saved = errno;
        after_ioctl(fd, req, arg);
        errno = saved;
    }
    return ret;
}
