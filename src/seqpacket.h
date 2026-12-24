/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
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
/* Both ends of a guest socketpair understand these ancillary descriptors.
 * Each state fd belongs to the corresponding guest right (-1 if absent).
 * Preserve the endpoint kind when a pair is passed on to another process. */
typedef struct {
    int fds[HL_SEQPACKET_MAX_FDS];
    uint64_t stream_pairs;
} hl_rights_state_t;

ssize_t hl_pair_sendmsg(int fd, const struct msghdr *msg, int flags,
                        bool record, const hl_rights_state_t *state);
ssize_t hl_pair_recvmsg(int fd, struct msghdr *msg, int flags, bool record,
                        hl_seqpacket_cred_t *credentials, hl_rights_state_t *state);

#endif
