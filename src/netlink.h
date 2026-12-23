/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
#ifndef HL_NETLINK_H
#define HL_NETLINK_H
#include "guest.h"
#include "fd_object.h"
#include <stdint.h>

int64_t hl_netlink_socket(int type, int protocol);
int64_t hl_netlink_bind(guest_t *g, int fd, uint64_t addr, uint32_t length);
int64_t hl_netlink_connect(guest_t *g, int fd, uint64_t addr, uint32_t length);
int64_t hl_netlink_name(guest_t *g, int fd, uint64_t addr, uint64_t length,
                         int peer);
int64_t hl_netlink_sendto(guest_t *g, int fd, uint64_t data, uint64_t length,
                           int flags, uint64_t addr, uint32_t addrlen);
int64_t hl_netlink_recvfrom(guest_t *g, int fd, uint64_t data, uint64_t length,
                             int flags, uint64_t addr, uint64_t addrlen);
int64_t hl_netlink_sendmsg(guest_t *g, int fd, uint64_t message, int flags);
int64_t hl_netlink_recvmsg(guest_t *g, int fd, uint64_t message, int flags);
int64_t hl_netlink_getopt(guest_t *g, int fd, int level, int option,
                           uint64_t value, uint64_t length);
#define HL_NETLINK_AUX_FDS 5
int hl_netlink_export(hl_open_file_t *of, int fds[HL_NETLINK_AUX_FDS]);
/* Consumes all handles, including on failure. */
int hl_netlink_attach(int guest_fd, const int fds[HL_NETLINK_AUX_FDS]);
/* Serialize closes of auxiliary control-file copies with native record locks. */
void hl_netlink_close_aux(int fd);
#endif
