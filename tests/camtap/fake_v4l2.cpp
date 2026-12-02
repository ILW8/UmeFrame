// Test-only: a fake V4L2 multiplanar MMAP camera behind ioctl(), preloaded AFTER the camtap shim so the shim's
// RTLD_NEXT lands here. Any fd whose path is /dev/video77 is the fake camera: 1056x1024 GREY + 1 metadata plane,
// 4 buffers, frames generated on DQBUF with a moving gradient and a counter in the metadata.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static const unsigned W = 1056, H = 1024, META = 4096, NBUF = 4;
static int memfds[NBUF][2] = {{-1,-1},{-1,-1},{-1,-1},{-1,-1}};
static unsigned seq = 0, next_buf = 0;
static bool is_fake(int fd) {
    char l[64], t[128] = {}; snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
    return readlink(l, t, sizeof t - 1) > 0 && strcmp(t, "/dev/video77") == 0;
}
static void ensure_bufs() {
    for (unsigned b = 0; b < NBUF; ++b) for (int p = 0; p < 2; ++p) if (memfds[b][p] < 0) {
        memfds[b][p] = memfd_create("fakebuf", MFD_CLOEXEC);
        if (ftruncate(memfds[b][p], p ? META : W * H) != 0) {}
    }
}
extern "C" __attribute__((visibility("default"))) int ioctl(int fd, unsigned long req, ...) {
    va_list ap; va_start(ap, req); void* arg = va_arg(ap, void*); va_end(ap);
    if (!is_fake(fd)) {
        auto real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
        return real(fd, req, arg);
    }
    ensure_bufs();
    switch (req) {
    case VIDIOC_S_FMT: case VIDIOC_G_FMT: {
        auto* f = (v4l2_format*)arg; f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        f->fmt.pix_mp.width = W; f->fmt.pix_mp.height = H; f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_GREY;
        f->fmt.pix_mp.num_planes = 2; f->fmt.pix_mp.plane_fmt[0].bytesperline = W; f->fmt.pix_mp.plane_fmt[1].bytesperline = 0;
        return 0; }
    case VIDIOC_REQBUFS: ((v4l2_requestbuffers*)arg)->count = NBUF; return 0;
    case VIDIOC_QUERYBUF: { auto* b = (v4l2_buffer*)arg; b->m.planes[0].length = W * H; b->m.planes[1].length = META;
        b->m.planes[0].data_offset = b->m.planes[1].data_offset = 0; b->length = 2; return 0; }
    case VIDIOC_EXPBUF: { auto* e = (v4l2_exportbuffer*)arg; e->fd = fcntl(memfds[e->index][e->plane], F_DUPFD_CLOEXEC, 0); return 0; }
    case VIDIOC_QBUF: case VIDIOC_STREAMON: case VIDIOC_STREAMOFF: return 0;
    case VIDIOC_DQBUF: {
        auto* b = (v4l2_buffer*)arg; unsigned idx = next_buf; next_buf = (next_buf + 1) % NBUF;
        void* m = mmap(nullptr, W * H, PROT_WRITE, MAP_SHARED, memfds[idx][0], 0);
        for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) ((unsigned char*)m)[y * W + x] = (unsigned char)((x + y + seq * 4) / 8);
        munmap(m, W * H);
        void* mm = mmap(nullptr, META, PROT_WRITE, MAP_SHARED, memfds[idx][1], 0); memcpy(mm, &seq, 4); munmap(mm, META);
        b->index = idx; b->sequence = seq++; b->timestamp.tv_sec = seq / 90; b->timestamp.tv_usec = (seq % 90) * 11111;
        b->m.planes[0].bytesused = W * H; b->m.planes[1].bytesused = 1208; b->length = 2;
        return 0; }
    }
    errno = ENOTTY; return -1;
}
