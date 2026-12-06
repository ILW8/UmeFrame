// Test-only stand-in for XRService: drives the fake camera like a V4L2 app would, ~90 fps for N seconds.
// Also checks the shim passes results/errno through unchanged for ordinary ioctls, and that it follows a camera whose
// fd is above 1024 (the real XRService's cameras end up there after a few passthrough switches).
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>
int main(int argc, char** argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 3;
    int fails = 0;
    // Non-camera ioctls must be untouched.
    int devnull = open("/dev/null", O_RDONLY);
    errno = 0; int r = ioctl(devnull, VIDIOC_DQBUF, nullptr);
    if (r != -1 || errno != ENOTTY) { printf("FAIL: /dev/null ioctl r=%d errno=%d\n", r, errno); ++fails; }
    int pfd[2]; if (pipe(pfd) != 0) return 2;
    if (write(pfd[1], "abc", 3) != 3) return 2;
    int avail = -1; r = ioctl(pfd[0], FIONREAD, &avail);
    if (r != 0 || avail != 3) { printf("FAIL: FIONREAD r=%d avail=%d\n", r, avail); ++fails; }

    int fd = open("/dev/video77", O_RDWR);
    rlimit rl{};
    getrlimit(RLIMIT_NOFILE, &rl);
    if (rl.rlim_cur < 2048 && rl.rlim_max >= 2048) { rl.rlim_cur = 2048; setrlimit(RLIMIT_NOFILE, &rl); }
    if (dup2(fd, 1500) != 1500) { printf("FAIL: can't move the camera fd to 1500 (open-file limit)\n"); return 2; }
    close(fd);
    fd = 1500;
    v4l2_format f{}; f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; ioctl(fd, VIDIOC_S_FMT, &f);
    v4l2_requestbuffers rb{}; rb.count = 4; rb.type = f.type; rb.memory = V4L2_MEMORY_MMAP; ioctl(fd, VIDIOC_REQBUFS, &rb);
    unsigned frames = 0;
    for (int i = 0; i < secs * 90; ++i) {
        v4l2_plane pl[2] = {}; v4l2_buffer b{}; b.type = f.type; b.memory = V4L2_MEMORY_MMAP; b.m.planes = pl; b.length = 2;
        if (ioctl(fd, VIDIOC_DQBUF, &b) == 0) {
            ++frames;
            if (b.length != 2 || pl[0].bytesused != 1056u * 1024u) { printf("FAIL: DQBUF result changed\n"); ++fails; break; }
        }
        ioctl(fd, VIDIOC_QBUF, &b);
        usleep(11111);
    }
    printf("fake XRService: %u frames, %d failures\n", frames, fails);
    return fails ? 1 : 0;
}
