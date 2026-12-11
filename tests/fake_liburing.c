// A stand-in for liburing's three entry points that register fixed buffers
// (hold_calls_test.cpp): the same names at the same symbol versions, each a
// plain io_uring_register system call. libsmash wraps the real library's by
// name and version, and liburing is not something the build can count on.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/io_uring.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

struct io_uring { int ring_fd; };
#define EXPORT __attribute__((visibility("default")))

EXPORT int io_uring_register_buffers(struct io_uring* ring, const struct iovec* iov, unsigned nr) {
    return syscall(SYS_io_uring_register, ring->ring_fd, IORING_REGISTER_BUFFERS, iov, nr) < 0 ? -errno : 0;
}

EXPORT int io_uring_register_buffers_tags(struct io_uring* ring, const struct iovec* iov, const __u64* tags,
                                   unsigned nr) {
    struct io_uring_rsrc_register reg = {0};
    reg.nr = nr;
    reg.data = (unsigned long)iov;
    reg.tags = (unsigned long)tags;
    return syscall(SYS_io_uring_register, ring->ring_fd, IORING_REGISTER_BUFFERS2, &reg, sizeof(reg)) < 0
               ? -errno : 0;
}

EXPORT int io_uring_register_buffers_update_tag(struct io_uring* ring, unsigned off, const struct iovec* iov,
                                         const __u64* tags, unsigned nr) {
    struct io_uring_rsrc_update2 up = {0};
    up.offset = off;
    up.data = (unsigned long)iov;
    up.tags = (unsigned long)tags;
    up.nr = nr;
    const long rc = syscall(SYS_io_uring_register, ring->ring_fd, IORING_REGISTER_BUFFERS_UPDATE, &up,
                            sizeof(up));
    return rc < 0 ? -errno : (int)rc;
}
