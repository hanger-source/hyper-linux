/* SPDX-License-Identifier: Apache-2.0
 * V4L2 capture endpoint. The application owning the camera handles format,
 * queue and stream state. The same socket supplies poll/select/epoll readiness.
 */
#include "video.h"
#include "video_wire.h"
#include "syscall.h"
#include "syscall_internal.h"
#include "syscall_proc.h"
#include "syscall_signal.h"
#include "device.h"
#include "fd_object.h"
#include "trace.h"
#include "vfs.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static const char *endpoint;

int hl_video_bind(const char *path) {
    struct stat st;
    if (!path || path[0] != '/' ||
        strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path) ||
        lstat(path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077))
        return -1;
    /* Keep the socket out of the guest filesystem. The virtual mount
     * travels with the rest of the process's VFS across fork/exec. */
    if (hl_vfs_add_bind("/dev", "", HL_MOUNT_VIRTUAL) < 0) return -1;
    return hl_vfs_add_bind("/dev/video0", path, HL_MOUNT_RO | HL_MOUNT_VIRTUAL);
}

static int transfer(int fd, void *data, size_t size, int sending) {
    unsigned char *bytes = data;
    while (size) {
        ssize_t n = sending ? send(fd, bytes, size, 0) : recv(fd, bytes, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        size -= (size_t)n;
        bytes += n;
    }
    return 0;
}

static int exchange(hl_open_file_t *of, int fd, hl_video_request *request,
                    int *memory) {
    pthread_mutex_t *lock = of->state;
    pthread_mutex_lock(lock);
    int rc = -LINUX_EIO;
    if (transfer(fd, request, sizeof(*request), 1)) goto broken;
    for (;;) {
        unsigned char status;
        struct iovec iov = { &status, 1 };
        union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control;
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
                              .msg_control = control.bytes,
                              .msg_controllen = sizeof(control.bytes) };
        ssize_t n = recvmsg(fd, &msg, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1) goto broken;
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        if (c) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
                c->cmsg_len != CMSG_LEN(sizeof(int))) goto broken;
            int mapped;
            memcpy(&mapped, CMSG_DATA(c), sizeof(mapped));
            if (!memory || status || fcntl(mapped, F_SETFD, FD_CLOEXEC) < 0) {
                close(mapped);
                goto broken;
            }
            *memory = mapped;
        }
        if (status == HL_VIDEO_READY) continue;
        if (status) rc = -(int)status;
        else {
            if (memory && *memory < 0) goto broken;
            if ((request->command & HL_VIDEO_READ) &&
                transfer(fd, request->data, HL_VIDEO_SIZE(request->command), 0)) goto broken;
            rc = 0;
        }
        break;
    }
    pthread_mutex_unlock(lock);
    return rc;
broken:
    shutdown(fd, SHUT_RDWR);
    pthread_mutex_unlock(lock);
    return -LINUX_EIO;
}

int hl_video_map(int fd, uint64_t offset, uint64_t length) {
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    hl_video_request req = { .command = HL_VIDEO_MAP, .map = {offset, length} };
    int copy = -1;
    int rc = ref.of && ref.of->kind == FD_VIDEO
        ? exchange(ref.of, ref.host_fd, &req, &copy) : -LINUX_EBADF;
    hl_fd_put(&ref);
    if (rc < 0) return rc;
    struct stat st;
    /* Darwin POSIX shm objects have no file type bits. A regular file or
     * device must never be substituted for a camera's anonymous storage. */
    if (fstat(copy, &st) || (st.st_mode & S_IFMT) || st.st_uid != geteuid() ||
        st.st_size < 0 || offset > (uint64_t)st.st_size ||
        length > (uint64_t)st.st_size - offset) {
        close(copy);
        return -LINUX_EINVAL;
    }
    return copy;
}

static int64_t video_ioctl(hl_open_file_t *of, int fd, guest_t *g,
                           uint64_t cmd, uint64_t addr) {
    hl_video_request request = { .command = (uint32_t)cmd };
    size_t size = HL_VIDEO_SIZE(cmd);
    if (((cmd >> 8) & 255) != 'V' || size > sizeof(request.data) || !size)
        return -LINUX_ENOTTY;
    if ((cmd & HL_VIDEO_WRITE) && guest_read(g, addr, request.data, size) < 0)
        return -LINUX_EFAULT;
    for (;;) {
        int rc = exchange(of, fd, &request, NULL);
        if (hl_trace_on(HL_TRACE_DEV))
            hl_trace(HL_TRACE_DEV, "video ioctl nr=%u result=%d", (unsigned)cmd & 255, rc);
        if (rc != -LINUX_EAGAIN || request.command != HL_VIDEO_DQBUF ||
            (atomic_load(&of->status_flags) & LINUX_O_NONBLOCK)) {
            if (rc == 0 && (cmd & HL_VIDEO_READ) && guest_write(g, addr, request.data, size) < 0)
                return -LINUX_EFAULT;
            return rc;
        }
        /* Wait outside the control lock: another thread may queue a buffer
         * or stop the stream. Recheck state after a bounded wait. */
        struct pollfd pfd = {fd, POLLIN, 0};
        if (poll(&pfd, 1, 250) < 0 || signal_pending() ||
            atomic_load(&exit_group_requested)) return -LINUX_EINTR;
    }
}

static int64_t no_io(hl_open_file_t *of, int host_fd, guest_t *g,
                     uint64_t buf, uint64_t count) {
    return -LINUX_EINVAL; /* V4L2_CAP_STREAMING, not V4L2_CAP_READWRITE */
}

static void video_destroy(hl_open_file_t *of) {
    pthread_mutex_destroy(of->state);
    free(of->state);
}

static const hl_fd_ops_t video_ops = {
    .ioctl = video_ioctl, .read = no_io, .write = no_io, .destroy = video_destroy,
};

static hl_open_file_t *description(int flags) {
    pthread_mutex_t *lock = malloc(sizeof(*lock));
    if (!lock) return NULL;
    if (pthread_mutex_init(lock, NULL)) { free(lock); return NULL; }
    hl_open_file_t *of = hl_open_file_create(FD_VIDEO, &video_ops,
        (uint32_t)flags & (3 | LINUX_O_NONBLOCK), lock);
    if (!of) { pthread_mutex_destroy(lock); free(lock); }
    return of;
}

int hl_video_import(int gfd, int host_fd, int flags) {
    hl_open_file_t *of = description(flags);
    if (!of) return -1;
    hl_descriptor_t *d = hl_descriptor_create(of, host_fd, flags & LINUX_O_CLOEXEC,
                                               FD_VIDEO, NULL);
    if (!d) { hl_open_file_release(of); return -1; }
    fd_table[gfd].of = of;
    fd_table[gfd].desc = d;
    hl_fd_sync_legacy(gfd);
    return 0;
}

static int64_t video_open(const char *name, int flags, int mode) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (!endpoint || strlcpy(addr.sun_path, endpoint, sizeof(addr.sun_path)) >= sizeof(addr.sun_path))
        return -LINUX_ENODEV;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return linux_errno();
    int one = 1;
    struct timeval timeout = { .tv_sec = 45 };
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        connect(fd, (struct sockaddr *)&addr, sizeof(addr))) {
        close(fd);
        return -LINUX_ENODEV;
    }
    hl_open_file_t *of = description(flags);
    if (!of) { close(fd); return -LINUX_ENOMEM; }
    int gfd = hl_fd_install(of, fd, flags & LINUX_O_CLOEXEC);
    return gfd >= 0 ? gfd : -LINUX_EMFILE;
}

void hl_video_register(void) {
    static const hl_device_ops_t ops = { .open = video_open };
    static const hl_device_node_t node = { "video0", &ops, S_IFCHR | 0600, 81, 0 };
    hl_vfs_t *v = hl_vfs_get();
    for (int i = 0; i < v->nmounts; i++) {
        const hl_mount_t *m = &v->mounts[i];
        if ((m->flags & HL_MOUNT_VIRTUAL) && !strcmp(m->guest_prefix, "/dev/video0")
            && m->host_path[0]) {
            endpoint = m->host_path;
            hl_device_register(&node);
            return;
        }
    }
}
