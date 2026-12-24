/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
/* Exercise the actual Darwin record transport, including native fork.
 * SPDX-License-Identifier: Apache-2.0 */
#include "seqpacket.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static ssize_t send_record(int fd, const void *data, size_t size, int passed) {
    struct iovec iov = { (void *)data, size };
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (passed >= 0) {
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_len = CMSG_LEN(sizeof(int));
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(c), &passed, sizeof(passed));
    }
    return hl_seqpacket_sendmsg(fd, &msg, 0);
}

static ssize_t receive_record(int fd, void *data, size_t size, int flags,
                               int *passed, int *out_flags) {
    struct iovec iov = { data, size };
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (passed) {
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        *passed = -1;
    }
    ssize_t n = hl_seqpacket_recvmsg(fd, &msg, flags);
    if (n < 0 && errno != EAGAIN && errno != EOPNOTSUPP)
        fprintf(stderr, "seqpacket receive failed: errno=%d (%s)\n",
                errno, strerror(errno));
    if (passed && msg.msg_controllen) {
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        assert(c && c->cmsg_type == SCM_RIGHTS);
        memcpy(passed, CMSG_DATA(c), sizeof(*passed));
    }
    if (out_flags) *out_flags = msg.msg_flags;
    return n;
}

typedef struct { int fd; int tag; } writer_t;

static void *writer(void *opaque) {
    writer_t *w = opaque;
    for (int i = 0; i < 100; i++) {
        int record[2] = { w->tag, i };
        assert(send_record(w->fd, record, sizeof(record), -1) == sizeof(record));
    }
    return NULL;
}

static void check_blocked_rights(void) {
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    int mode = fcntl(pair[0], F_GETFL);
    assert(mode >= 0 && fcntl(pair[0], F_SETFL, mode | O_NONBLOCK) == 0);
    char data[8192] = {0};
    ssize_t n;
    size_t queued = 0;
    while ((n = send(pair[0], data, sizeof(data), 0)) > 0)
        queued += (size_t)n;
    assert(queued && errno == EAGAIN);
    assert(fcntl(pair[0], F_SETFL, mode) == 0);
    struct timeval timeout = {0, 50000};
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(send_record(pair[0], "x", 1, -1) < 0 && errno == EAGAIN);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(pair[0]);
        usleep(20000);
        while (queued) {
            n = read(pair[1], data, queued < sizeof(data) ? queued : sizeof(data));
            assert(n > 0);
            queued -= (size_t)n;
        }
        assert(receive_record(pair[1], data, sizeof(data), 0, NULL, NULL) == 1);
        _exit(data[0] == 'y' ? 0 : 1);
    }
    close(pair[1]);
    timeout = (struct timeval){2, 0};
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(send_record(pair[0], "y", 1, -1) == 1);
    close(pair[0]);
    int status;
    assert(waitpid(child, &status, 0) == child && status == 0);
}

int main(void) {
    alarm(20);
    check_blocked_rights();
    int sv[2], pipes[2], flags, passed;
    char buffer[32];
    assert(hl_seqpacket_pair(sv) == 0);
    assert(hl_seqpacket_is_fd(sv[0]) && hl_seqpacket_is_fd(sv[1]));
    assert(receive_record(sv[1], buffer, sizeof(buffer), MSG_DONTWAIT,
                          NULL, NULL) < 0 && errno == EAGAIN);
    assert(send_record(sv[0], "abc", 3, -1) == 3);
    assert(send_record(sv[0], "defgh", 5, -1) == 5);
    assert(receive_record(sv[1], buffer, 1, MSG_PEEK, NULL, &flags) == -1);
    assert(errno == EOPNOTSUPP);
    assert(receive_record(sv[1], buffer, 1, 0, NULL, &flags) == 1);
    assert(buffer[0] == 'a' && (flags & MSG_TRUNC));
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, NULL, NULL) == 5);
    assert(memcmp(buffer, "defgh", 5) == 0);
    assert(send_record(sv[0], NULL, 0, -1) == 0);
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, NULL, &flags) == 0);
    assert(flags & MSG_EOR);
    assert(pipe(pipes) == 0);
    assert(send_record(sv[0], "fd", 2, pipes[1]) == 2);
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, &passed, NULL) == 2);
    assert(write(passed, "x", 1) == 1 && read(pipes[0], buffer, 1) == 1);
    close(passed);
    assert(send_record(sv[0], "drop", 4, pipes[1]) == 4);
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, NULL, &flags) == 4);
    assert(flags & MSG_CTRUNC);
    close(pipes[0]);
    close(pipes[1]);

    /* Passing the transport itself retains its identity and record behavior. */
    int other[2];
    assert(hl_seqpacket_pair(other) == 0);
    assert(send_record(sv[0], "s", 1, other[0]) == 1);
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, &passed, NULL) == 1);
    assert(hl_seqpacket_is_fd(passed));
    close(other[0]);
    assert(send_record(passed, "record", 6, -1) == 6);
    assert(receive_record(other[1], buffer, sizeof(buffer), 0, NULL, NULL) == 6);
    close(passed);
    assert(receive_record(other[1], buffer, sizeof(buffer), 0, NULL, NULL) == 0);
    close(other[1]);

    /* Concurrent producers must not splice payloads or lose record ordering. */
    writer_t writers[2] = { {sv[0], 0}, {sv[0], 1} };
    pthread_t threads[2];
    for (int i = 0; i < 2; i++)
        assert(pthread_create(&threads[i], NULL, writer, &writers[i]) == 0);
    int expected[2] = {0};
    for (int i = 0; i < 200; i++) {
        int record[2];
        assert(receive_record(sv[1], record, sizeof(record), 0, NULL, NULL) ==
               sizeof(record));
        assert(record[0] >= 0 && record[0] < 2);
        assert(record[1] == expected[record[0]]++);
    }
    for (int i = 0; i < 2; i++) pthread_join(threads[i], NULL);
    int alias = dup(sv[0]);
    assert(alias >= 0);
    close(sv[0]);
    assert(hl_seqpacket_is_fd(alias));
    assert(shutdown(alias, SHUT_RD) == 0);
    assert(shutdown(sv[1], SHUT_WR) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(sv[1]);
        int status = send_record(alias, "fork", 4, -1) == 4 ? 0 : 1;
        close(alias);
        _exit(status);
    }
    close(alias);
    struct pollfd pollfd = { sv[1], POLLIN, 0 };
    assert(poll(&pollfd, 1, 2000) == 1);
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, NULL, NULL) == 4);
    assert(memcmp(buffer, "fork", 4) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && status == 0);
    assert(poll(&pollfd, 1, 2000) == 1);
    assert(receive_record(sv[1], buffer, sizeof(buffer), 0, NULL, NULL) == 0);
    close(sv[1]);
    puts("seqpacket host transport passed");
    return 0;
}
