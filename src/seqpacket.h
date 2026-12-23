/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Record transport for Linux AF_UNIX socketpairs on Darwin.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef HL_SEQPACKET_H
#define HL_SEQPACKET_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>

/* Payload files are anonymous and bounded; the native socket owns queued fds. */
#define HL_SEQPACKET_MAX_RECORD (1024U * 1024U)
#define HL_SEQPACKET_MAX_FDS 60

typedef struct {
    int32_t pid;
    uint32_t uid, gid;
} hl_seqpacket_cred_t;

typedef struct {
    int fd;
    void *mapping;
} hl_seqpacket_state_t;

void hl_seqpacket_set_identity(int32_t pid, uint32_t uid, uint32_t gid);
int hl_seqpacket_state_open(hl_seqpacket_state_t *state, int fd);
void hl_seqpacket_state_close(hl_seqpacket_state_t *state);
int hl_seqpacket_passcred(hl_seqpacket_state_t *state);
void hl_seqpacket_set_passcred(hl_seqpacket_state_t *state, int enabled);
hl_seqpacket_cred_t hl_seqpacket_peercred(hl_seqpacket_state_t *state);

int hl_seqpacket_pair(int fds[2]);
bool hl_seqpacket_is_fd(int fd);
ssize_t hl_seqpacket_sendmsg(int fd, const struct msghdr *msg, int flags);
ssize_t hl_seqpacket_recvmsg(int fd, struct msghdr *msg, int flags);
/* state_fds parallels the SCM_RIGHTS array; -1 denotes an ordinary fd.
 * The receiver owns returned state fds, just like returned SCM_RIGHTS fds. */
ssize_t hl_seqpacket_sendmsg_state(int fd, const struct msghdr *msg, int flags,
                                  const int *state_fds);
ssize_t hl_seqpacket_recvmsg_state(int fd, struct msghdr *msg, int flags,
                                  hl_seqpacket_cred_t *credentials,
                                  int *state_fds);

#endif
