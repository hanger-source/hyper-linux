/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
/* AF_UNIX record transport on a native connection.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Each record sends exactly one byte with SCM_RIGHTS: an anonymous
 * payload file followed by the record's ancillary fds. Receiving one byte
 * therefore consumes exactly one record, even with concurrent writers.
 * The connection supplies blocking, poll/kqueue, shutdown and last-close
 * semantics; Darwin owns all queued references, including across fork.
 * Stream pairs use the same ancillary header only when passing rights.
 * Their bytes always travel directly in the original iovecs.
 */
#include "seqpacket.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static hl_seqpacket_cred_t identity;

typedef struct {
    uint64_t magic;
    atomic_int passcred;
    hl_seqpacket_cred_t peer;
} endpoint_state_t;

typedef struct {
    uint64_t state_mask;
    uint64_t stream_pairs;
    hl_seqpacket_cred_t sender;
    uint32_t reserved;
} record_header_t;

void hl_seqpacket_set_identity(int32_t pid, uint32_t uid, uint32_t gid) {
    identity = (hl_seqpacket_cred_t){ pid, uid, gid };
}

static hl_seqpacket_cred_t sender_credentials(void) {
    return identity.pid ? identity :
           (hl_seqpacket_cred_t){ getpid(), getuid(), getgid() };
}

static int temp_name(char *out, size_t capacity, const char *name) {
    const char *base = getenv("TMPDIR");
    if (!base || base[0] != '/') base = "/tmp";
    int n = snprintf(out, capacity, "%s/%s", base, name);
    if (n < 0 || (size_t)n >= capacity) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

/* An anonymous shared file keeps endpoint options shared by aliases and
 * processes. SCM_RIGHTS transfers its lifetime together with the socket. */
int hl_seqpacket_state_open(hl_seqpacket_state_t *state, int fd) {
    int created = fd < 0;
    state->fd = -1;
    state->mapping = MAP_FAILED;
    if (created) {
        char name[1024];
        if (temp_name(name, sizeof(name), "hl-sp-state-XXXXXX") < 0) return -1;
        fd = mkstemp(name);
        if (fd < 0) return -1;
        unlink(name);
        if (ftruncate(fd, sizeof(endpoint_state_t)) < 0) goto fail;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
        st.st_size != sizeof(endpoint_state_t)) {
        errno = EPROTO;
        goto fail;
    }
    endpoint_state_t *p = mmap(NULL, sizeof(*p), PROT_READ | PROT_WRITE,
                               MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) goto fail;
    if (created) {
        p->magic = UINT64_C(0x484c535053544154);
        atomic_init(&p->passcred, 0);
        p->peer = sender_credentials();
    } else if (p->magic != UINT64_C(0x484c535053544154)) {
        munmap(p, sizeof(*p));
        errno = EPROTO;
        goto fail;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    state->fd = fd;
    state->mapping = p;
    return 0;
fail: {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
}

void hl_seqpacket_state_close(hl_seqpacket_state_t *state) {
    if (state->mapping != MAP_FAILED)
        munmap(state->mapping, sizeof(endpoint_state_t));
    if (state->fd >= 0) close(state->fd);
}

int hl_seqpacket_passcred(hl_seqpacket_state_t *state) {
    return atomic_load(&((endpoint_state_t *)state->mapping)->passcred);
}

void hl_seqpacket_set_passcred(hl_seqpacket_state_t *state, int enabled) {
    atomic_store(&((endpoint_state_t *)state->mapping)->passcred, !!enabled);
}

hl_seqpacket_cred_t hl_seqpacket_peercred(hl_seqpacket_state_t *state) {
    return ((endpoint_state_t *)state->mapping)->peer;
}

static void unix_address(struct sockaddr_un *sa, const char *path) {
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    snprintf(sa->sun_path, sizeof(sa->sun_path), "%s", path);
    sa->sun_len = (uint8_t)(offsetof(struct sockaddr_un, sun_path) +
                           strlen(sa->sun_path) + 1);
}

int hl_seqpacket_pair(int fds[2]) {
    /* Unlinked local addresses identify the transport after SCM_RIGHTS.
     * Plain socketpair has no stable, transferable endpoint tag. */
    char dir[sizeof(((struct sockaddr_un *)0)->sun_path) - 3];
    char server[sizeof(((struct sockaddr_un *)0)->sun_path)];
    char client[sizeof(server)];
    if (temp_name(dir, sizeof(dir), "hl-sp-XXXXXX") < 0) return -1;
    if (!mkdtemp(dir)) return -1;
    snprintf(server, sizeof(server), "%s/a", dir);
    snprintf(client, sizeof(client), "%s/b", dir);
    int listener = -1, outgoing = -1, incoming = -1;
    struct sockaddr_un sa;
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0) goto fail;
    unix_address(&sa, server);
    if (bind(listener, (struct sockaddr *)&sa, sa.sun_len) < 0 ||
        listen(listener, 1) < 0) goto fail;
    outgoing = socket(AF_UNIX, SOCK_STREAM, 0);
    if (outgoing < 0) goto fail;
    unix_address(&sa, client);
    if (bind(outgoing, (struct sockaddr *)&sa, sa.sun_len) < 0) goto fail;
    unix_address(&sa, server);
    if (connect(outgoing, (struct sockaddr *)&sa, sa.sun_len) < 0) goto fail;
    incoming = accept(listener, NULL, NULL);
    if (incoming < 0) goto fail;
    close(listener);
    unlink(server);
    unlink(client);
    rmdir(dir);
    fds[0] = outgoing;
    fds[1] = incoming;
    for (int i = 0; i < 2; i++) {
        int one = 1, buffer = 128 * 1024;
        setsockopt(fds[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        setsockopt(fds[i], SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
        setsockopt(fds[i], SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    }
    return 0;
fail: {
        int saved = errno;
        if (listener >= 0) close(listener);
        if (outgoing >= 0) close(outgoing);
        if (incoming >= 0) close(incoming);
        unlink(server);
        unlink(client);
        rmdir(dir);
        errno = saved;
        return -1;
    }
}

bool hl_seqpacket_is_fd(int fd) {
    struct sockaddr_un sa = {0};
    socklen_t len = sizeof(sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &len) < 0 ||
        sa.sun_family != AF_UNIX) return false;
    sa.sun_path[sizeof(sa.sun_path) - 1] = '\0';
    const char *tag = strstr(sa.sun_path, "/hl-sp-");
    if (!tag) return false;
    tag += strlen("/hl-sp-");
    return strlen(tag) == 8 && tag[6] == '/' &&
           (tag[7] == 'a' || tag[7] == 'b');
}

ssize_t hl_seqpacket_sendmsg(int fd, const struct msghdr *msg, int flags) {
    return hl_pair_sendmsg(fd, msg, flags, true, NULL);
}

/* Darwin compares SCM_RIGHTS against the *remaining* stream buffer and
 * returns EMSGSIZE even for one byte on a full socket. A valid control
 * message that fits an empty queue is backpressure. Never resend after a
 * partial write: the rights went with the first byte. */
static ssize_t send_rights(int fd, const struct msghdr *wire, int flags) {
    ssize_t n = sendmsg(fd, wire, flags);
    if (n >= 0 || errno != EMSGSIZE) return n;
    int capacity;
    socklen_t len = sizeof(capacity);
    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &capacity, &len) < 0) return -1;
    if (capacity <= (int)wire->msg_controllen) {
        errno = EMSGSIZE;
        return -1;
    }
    int mode = fcntl(fd, F_GETFL);
    if (mode < 0) return -1;
    if ((flags & MSG_DONTWAIT) || (mode & O_NONBLOCK)) {
        errno = EAGAIN;
        return -1;
    }

    struct timeval timeout;
    len = sizeof(timeout);
    if (getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, &len) < 0) return -1;
    uint64_t limit = (uint64_t)timeout.tv_sec * 1000000000 + timeout.tv_usec * 1000;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    /* A guest close must not remove the filter under a sleeping sender
     * or redirect the pending write to a recycled descriptor number. */
    int held = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (held < 0) return -1;
    int kq = kqueue();
    if (kq < 0) {
        int saved = errno;
        close(held);
        errno = saved;
        return -1;
    }
    /* Wait for room for the ancillary data AND its first byte, regardless
     * of the socket's normal low-water mark. Another writer may race us. */
    struct kevent change, event;
    EV_SET(&change, held, EVFILT_WRITE, EV_ADD | EV_ONESHOT, NOTE_LOWAT,
           wire->msg_controllen + 1, NULL);
    do {
        struct timespec left;
        if (limit) {
            uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
            if (elapsed >= limit) { errno = EAGAIN; break; }
            left.tv_sec = (time_t)((limit - elapsed) / 1000000000);
            left.tv_nsec = (long)((limit - elapsed) % 1000000000);
        }
        int ready = kevent(kq, &change, 1, &event, 1, limit ? &left : NULL);
        if (ready < 0) break;
        if (!ready) { errno = EAGAIN; break; }
        if (event.flags & EV_ERROR) { errno = (int)event.data; break; }
        n = sendmsg(held, wire, flags | MSG_DONTWAIT);
    } while (n < 0 && (errno == EMSGSIZE || errno == EAGAIN));
    int saved = errno;
    close(kq);
    close(held);
    errno = saved;
    return n;
}

ssize_t hl_pair_sendmsg(int fd, const struct msghdr *msg, int flags,
                        bool record, const hl_rights_state_t *state) {
    if (flags & MSG_OOB) { errno = EOPNOTSUPP; return -1; }
    size_t size = 0;
    for (int i = 0; record && i < msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len > HL_SEQPACKET_MAX_RECORD - size) {
            errno = EMSGSIZE;
            return -1;
        }
        size += msg->msg_iov[i].iov_len;
    }
    int rights[2 * HL_SEQPACKET_MAX_FDS + 1];
    size_t nrights = 1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(msg); c;
         c = CMSG_NXTHDR(msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
            c->cmsg_len < CMSG_LEN(0)) {
            errno = EOPNOTSUPP;
            return -1;
        }
        size_t bytes = c->cmsg_len - CMSG_LEN(0);
        if (bytes % sizeof(int) || bytes / sizeof(int) >
            HL_SEQPACKET_MAX_FDS + 1 - nrights) {
            errno = EINVAL;
            return -1;
        }
        memcpy(rights + nrights, CMSG_DATA(c), bytes);
        nrights += bytes / sizeof(int);
    }
    record_header_t header = {
        .sender = sender_credentials(),
        .stream_pairs = state ? state->stream_pairs : 0,
    };
    size_t user_rights = nrights - 1;
    for (size_t i = 0; state && i < user_rights; i++) {
        if (state->fds[i] >= 0) {
            header.state_mask |= UINT64_C(1) << i;
            rights[nrights++] = state->fds[i];
        }
    }
    char name[1024];
    if (temp_name(name, sizeof(name), "hl-record-XXXXXX") < 0) return -1;
    int payload = mkstemp(name);
    if (payload < 0) return -1;
    unlink(name);
    fcntl(payload, F_SETFD, FD_CLOEXEC);
    if (pwrite(payload, &header, sizeof(header), 0) != sizeof(header)) {
        int saved = errno;
        close(payload);
        errno = saved ? saved : EIO;
        return -1;
    }
    off_t offset = sizeof(header);
    for (int i = 0; record && i < msg->msg_iovlen; i++) {
        const char *p = msg->msg_iov[i].iov_base;
        size_t remaining = msg->msg_iov[i].iov_len;
        while (remaining) {
            ssize_t n = pwrite(payload, p, remaining, offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                int saved = n == 0 ? EIO : errno;
                close(payload);
                errno = saved;
                return -1;
            }
            p += n;
            offset += n;
            remaining -= (size_t)n;
        }
    }
    rights[0] = payload;
    union {
        struct cmsghdr alignment;
        char bytes[CMSG_SPACE(sizeof(rights))];
    } control;
    char token = 'R';
    struct iovec iov = { &token, 1 };
    struct msghdr wire = {
        .msg_iov = record ? &iov : msg->msg_iov,
        .msg_iovlen = record ? 1 : msg->msg_iovlen,
        .msg_control = control.bytes,
        .msg_controllen = (socklen_t)CMSG_SPACE(nrights * sizeof(int)),
    };
    struct cmsghdr *c = CMSG_FIRSTHDR(&wire);
    c->cmsg_len = (socklen_t)CMSG_LEN(nrights * sizeof(int));
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), rights, nrights * sizeof(int));
    ssize_t n = send_rights(fd, &wire, record ? flags & ~(MSG_EOR | MSG_TRUNC) : flags);
    int saved = errno;
    close(payload);
    errno = saved;
    return record && n >= 0 ? (ssize_t)size : n;
}

ssize_t hl_seqpacket_recvmsg(int fd, struct msghdr *msg, int flags) {
    return hl_pair_recvmsg(fd, msg, flags, true, NULL, NULL);
}

ssize_t hl_pair_recvmsg(int fd, struct msghdr *msg, int flags, bool record,
                        hl_seqpacket_cred_t *credentials, hl_rights_state_t *state) {
    /* Darwin MSG_PEEK masks SCM_RIGHTS as fd 0 instead of duplicating them.
     * Refuse without consuming the record; never expose or close those zeros. */
    if (!record && (!msg->msg_control || (flags & MSG_PEEK))) {
        struct msghdr data = *msg;
        data.msg_control = NULL;
        data.msg_controllen = 0;
        ssize_t n = recvmsg(fd, &data, flags);
        msg->msg_flags = data.msg_flags;
        msg->msg_namelen = data.msg_namelen;
        msg->msg_controllen = 0;
        return n;
    }
    if (flags & (MSG_OOB | MSG_PEEK)) { errno = EOPNOTSUPP; return -1; }
    union {
        struct cmsghdr alignment;
        char bytes[CMSG_SPACE((2 * HL_SEQPACKET_MAX_FDS + 1) * sizeof(int))];
    } control;
    char token = 0;
    struct iovec iov = { &token, 1 };
    struct msghdr wire = {
        .msg_iov = record ? &iov : msg->msg_iov,
        .msg_iovlen = record ? 1 : msg->msg_iovlen,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
    };
    ssize_t n = recvmsg(fd, &wire, record ? flags & ~(MSG_WAITALL | MSG_TRUNC) : flags);
    if (n < 0) return -1;
    socklen_t capacity = msg->msg_controllen;
    msg->msg_controllen = 0;
    msg->msg_namelen = 0;
    msg->msg_flags = record ? 0 : wire.msg_flags;
    if (!wire.msg_controllen && (!record || !n)) return n;
    int rights[2 * HL_SEQPACKET_MAX_FDS + 1];
    size_t nrights = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&wire); c;
         c = CMSG_NXTHDR(&wire, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
            c->cmsg_len >= CMSG_LEN(0)) {
            size_t bytes = c->cmsg_len - CMSG_LEN(0);
            size_t count = bytes / sizeof(int);
            if (count > 2 * HL_SEQPACKET_MAX_FDS + 1 - nrights)
                count = 2 * HL_SEQPACKET_MAX_FDS + 1 - nrights;
            memcpy(rights + nrights, CMSG_DATA(c), count * sizeof(int));
            nrights += count;
        }
    }
    int saved = EPROTO;
    struct stat st;
    if ((record && token != 'R') || nrights == 0 || (wire.msg_flags & MSG_CTRUNC))
        goto fail;
    if (fstat(rights[0], &st) < 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)sizeof(record_header_t) ||
        st.st_size > (off_t)(HL_SEQPACKET_MAX_RECORD + sizeof(record_header_t)) ||
        (!record && st.st_size != sizeof(record_header_t))) {
        if (getenv("HL_TRACE_SEQPACKET"))
            fprintf(stderr, "hl: seqpacket: invalid payload fd=%d errno=%d\n",
                    rights[0], errno);
        goto fail;
    }
    record_header_t header;
    if (pread(rights[0], &header, sizeof(header), 0) != sizeof(header))
        goto fail;
    size_t state_count = (size_t)__builtin_popcountll(header.state_mask);
    if (state_count > nrights - 1) goto fail;
    size_t user_rights = nrights - 1 - state_count;
    if (user_rights > HL_SEQPACKET_MAX_FDS ||
        ((header.state_mask | header.stream_pairs) >> user_rights) != 0 ||
        (header.state_mask & header.stream_pairs)) goto fail;
    if (state) state->stream_pairs = header.stream_pairs;
    if (credentials) *credentials = header.sender;
    size_t total = (size_t)st.st_size - sizeof(header), copied = 0;
    for (int i = 0; i < msg->msg_iovlen && copied < total; i++) {
        size_t remaining = msg->msg_iov[i].iov_len;
        if (remaining > total - copied) remaining = total - copied;
        char *p = msg->msg_iov[i].iov_base;
        while (remaining) {
            n = pread(rights[0], p, remaining, sizeof(header) + (off_t)copied);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { saved = n == 0 ? EIO : errno; goto fail; }
            copied += (size_t)n;
            remaining -= (size_t)n;
            p += n;
        }
    }
    close(rights[0]);
    rights[0] = -1;
    if (record) msg->msg_flags = copied < total ? MSG_TRUNC : MSG_EOR;
    size_t keep = 0;
    if (msg->msg_control && capacity >= CMSG_LEN(sizeof(int))) {
        keep = (capacity - CMSG_LEN(0)) / sizeof(int);
        if (keep > user_rights) keep = user_rights;
    }
    if (keep) {
        msg->msg_controllen = (socklen_t)CMSG_LEN(keep * sizeof(int));
        struct cmsghdr *c = CMSG_FIRSTHDR(msg);
        c->cmsg_len = msg->msg_controllen;
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(c), rights + 1, keep * sizeof(int));
    }
    if (keep < user_rights) msg->msg_flags |= MSG_CTRUNC;
    size_t state_index = 1 + user_rights;
    for (size_t i = 0; i < user_rights; i++) {
        int state_fd = -1;
        if (header.state_mask & (UINT64_C(1) << i))
            state_fd = rights[state_index++];
        if (i < keep) {
            if (state) state->fds[i] = state_fd;
            else if (state_fd >= 0) close(state_fd);
        } else {
            close(rights[i + 1]);
            if (state_fd >= 0) close(state_fd);
        }
    }
    return record ? (ssize_t)((flags & MSG_TRUNC) ? total : copied) : n;
fail:
    if (getenv("HL_TRACE_SEQPACKET"))
        fprintf(stderr, "hl: seqpacket: invalid record token=%d rights=%zu "
                        "wire_flags=%x errno=%d\n",
                token, nrights, wire.msg_flags, saved);
    for (size_t i = 0; i < nrights; i++)
        if (rights[i] >= 0) close(rights[i]);
    errno = saved;
    return -1;
}
