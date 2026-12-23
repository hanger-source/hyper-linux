/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Read-only NETLINK_ROUTE link/address snapshots and native route events.
 * Native datagrams provide packet boundaries/readiness; the unlinked control
 * page and peer endpoint are shared across dup/fork/exec, without a server. */
#include "netlink.h"
#include "syscall.h"
#include "syscall_net.h"
#include "syscall_internal.h"
#include "syscall_proc.h"
#include "trace.h"
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <stdatomic.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <poll.h>

#define NL_FAMILY 16
#define NL_LIMIT 65536
#define NL_GROUPS 0x113u /* LINK, reserved NOTIFY, IPv4/IPv6 IFADDR */
typedef struct { uint16_t family, pad; uint32_t pid, groups; } nl_address_t;
typedef struct {
    uint32_t length;
    uint16_t type, flags;
    uint32_t sequence, pid;
} nl_header_t;
typedef struct {
    _Atomic uint32_t port, connected, groups;
    _Atomic int error;
    uint32_t type;
} nl_control_t;
typedef struct {
    int peer, state, route, guard[2], stop[2];
    nl_control_t *control;
    pthread_t observer;
    _Atomic int stopping;
} nl_state_t;
typedef struct { unsigned char data[NL_LIMIT]; size_t size; } nl_reply_t;
typedef struct { uint32_t groups; int32_t error; } nl_envelope_t;

/* Native record locks serialize consumption of the shared PF_ROUTE queue
 * across processes. POSIX locks are process-owned, so local observers and
 * ALL closes of exported control handles also take this leaf mutex. */
static pthread_mutex_t native_lock = PTHREAD_MUTEX_INITIALIZER;
static int reserved_port_guard = -1;
static void *observe_routes(void *argument);

void hl_netlink_close_aux(int fd) {
    pthread_mutex_lock(&native_lock);
    close(fd);
    pthread_mutex_unlock(&native_lock);
}

static int endpoint_lock(nl_state_t *s) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    while (!atomic_load(&s->stopping)) {
        pthread_mutex_lock(&native_lock);
        if (fcntl(s->state, F_SETLK, &lock) == 0) return 0;
        int error = errno;
        pthread_mutex_unlock(&native_lock);
        if (error != EACCES && error != EAGAIN) { errno = error; return -1; }
        struct pollfd stop = {.fd = s->stop[0], .events = POLLIN};
        poll(&stop, 1, 5);
    }
    errno = ECANCELED;
    return -1;
}

static void endpoint_unlock(nl_state_t *s) {
    struct flock lock = {.l_type = F_UNLCK, .l_whence = SEEK_SET, .l_len = 1};
    fcntl(s->state, F_SETLK, &lock);
    pthread_mutex_unlock(&native_lock);
}

static void release_handles(nl_state_t *s) {
    if (s->control != MAP_FAILED)
        munmap(s->control, (size_t)getpagesize());
    pthread_mutex_lock(&native_lock);
    close(s->peer); close(s->state); close(s->route);
    close(s->guard[0]); close(s->guard[1]);
    if (s->stop[0] >= 0) close(s->stop[0]);
    if (s->stop[1] >= 0) close(s->stop[1]);
    if (reserved_port_guard >= 0) {
        struct pollfd guard = {.fd = reserved_port_guard, .events = POLLIN};
        if (poll(&guard, 1, 0) > 0 && (guard.revents & POLLHUP)) {
            close(reserved_port_guard);
            reserved_port_guard = -1;
        }
    }
    pthread_mutex_unlock(&native_lock);
    free(s);
}

static size_t aligned(size_t n) { return (n + 3) & ~(size_t)3; }
static int is_netlink(int fd) {
    return fd >= 0 && fd < FD_TABLE_SIZE && fd_table[fd].type == FD_NETLINK;
}

static void destroy(hl_open_file_t *of) {
    nl_state_t *s = of->state;
    atomic_store(&s->stopping, 1);
    char stop = 1;
    write(s->stop[1], &stop, 1);
    pthread_join(s->observer, NULL);
    release_handles(s);
}

/* Private envelopes preserve the source group even for MSG_PEEK and short
 * guest iovecs. Only the Linux payload is visible through any read API. */
static ssize_t receive_packet(nl_state_t *s, int fd, void *data, int flags,
                              uint32_t *groups) {
    int error = atomic_exchange(&s->control->error, 0);
    if (error) return -error;
    struct { nl_envelope_t envelope; unsigned char data[2048]; } packet;
    ssize_t size = recv(fd, &packet, sizeof(packet), flags);
    if (size < 0) return linux_errno();
    if (size < (ssize_t)sizeof(packet.envelope)) return -LINUX_EIO;
    if (packet.envelope.error) return -packet.envelope.error;
    size -= sizeof(packet.envelope);
    memcpy(data, packet.data, (size_t)size);
    if (groups) *groups = packet.envelope.groups;
    return size;
}

static int enqueue(nl_state_t *s, uint32_t groups, int error,
                    const void *data, size_t size) {
    nl_envelope_t envelope = {.groups = groups, .error = error};
    struct iovec iov[2] = {{&envelope, sizeof(envelope)}, {(void *)data, size}};
    struct msghdr message = {.msg_iov = iov, .msg_iovlen = size ? 2 : 1};
    return sendmsg(s->peer, &message, MSG_DONTWAIT) < 0 ? (int)linux_errno() : 0;
}

static int64_t read_packet(hl_open_file_t *of, int host_fd, guest_t *g,
                             uint64_t data, uint64_t length) {
    unsigned char packet[2048];
    ssize_t size = receive_packet(of->state, host_fd, packet, 0, NULL);
    if (size < 0) return size;
    size_t copy = (uint64_t)size < length ? (size_t)size : (size_t)length;
    return guest_write(g, data, packet, copy) < 0 ? -LINUX_EFAULT : (int64_t)copy;
}

static int64_t write_packet(hl_open_file_t *of, int host_fd, guest_t *g,
                              uint64_t data, uint64_t length);
static int64_t read_vectors(hl_open_file_t *of, int host_fd, guest_t *g,
                              uint64_t vectors, int count);
static int64_t write_vectors(hl_open_file_t *of, int host_fd, guest_t *g,
                               uint64_t vectors, int count);
static const hl_fd_ops_t netlink_ops = {
    .read = read_packet, .write = write_packet, .readv = read_vectors,
    .writev = write_vectors, .destroy = destroy,
};

/* Consumes all five handles, including on failure. */
static nl_state_t *state_new(const int fds[HL_NETLINK_AUX_FDS]) {
    nl_state_t *s = calloc(1, sizeof(*s));
    if (!s) {
        for (int i = 0; i < HL_NETLINK_AUX_FDS; i++) hl_netlink_close_aux(fds[i]);
        errno = ENOMEM; return NULL;
    }
    s->peer = fds[0]; s->state = fds[1]; s->route = fds[2];
    s->guard[0] = fds[3]; s->guard[1] = fds[4];
    s->stop[0] = s->stop[1] = -1;
    for (int i = 0; i < HL_NETLINK_AUX_FDS; i++)
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    s->control = mmap(NULL, (size_t)getpagesize(), PROT_READ | PROT_WRITE,
                       MAP_SHARED, s->state, 0);
    if (s->control != MAP_FAILED && pipe(s->stop) == 0) {
        fcntl(s->stop[0], F_SETFD, FD_CLOEXEC);
        fcntl(s->stop[1], F_SETFD, FD_CLOEXEC);
        int error = pthread_create(&s->observer, NULL, observe_routes, s);
        if (!error) return s;
        errno = error;
    }
    int error = errno;
    release_handles(s);
    errno = error;
    return NULL;
}

int64_t hl_netlink_socket(int type, int protocol) {
    int kind = type & 0xf;
    if (protocol != 0) return -LINUX_EPROTONOSUPPORT;
    if (kind != 2 && kind != 3) return -LINUX_ESOCKTNOSUPPORT;
    if (type & ~(0xf | LINUX_SOCK_CLOEXEC | LINUX_SOCK_NONBLOCK))
        return -LINUX_EINVAL;
    char directory[LINUX_PATH_MAX], path[LINUX_PATH_MAX];
    if (!confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory)) ||
        snprintf(path, sizeof(path), "%shl-netlink-XXXXXX", directory) >=
            (int)sizeof(path))
        return -LINUX_EIO;
    int control = mkstemp(path);
    if (control < 0) return linux_errno();
    unlink(path);
    fcntl(control, F_SETFD, FD_CLOEXEC);
    if (ftruncate(control, getpagesize()) < 0) {
        int error = errno; close(control); errno = error; return linux_errno();
    }
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) < 0) {
        int error = errno; close(control); errno = error; return linux_errno();
    }
    int capacity = 1024 * 1024;
    if (setsockopt(pair[0], SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity)) < 0) {
        int error = errno; close(pair[0]); close(pair[1]); close(control);
        errno = error; return linux_errno();
    }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    if (type & LINUX_SOCK_NONBLOCK) fcntl(pair[0], F_SETFL, O_NONBLOCK);
    int route = socket(PF_ROUTE, SOCK_RAW, AF_UNSPEC), guard[2];
    if (route < 0 || pipe(guard) < 0) {
        int error = errno;
        if (route >= 0) close(route);
        close(pair[0]); close(pair[1]); close(control);
        errno = error; return linux_errno();
    }
    fcntl(route, F_SETFL, O_NONBLOCK);
    const int auxiliary[HL_NETLINK_AUX_FDS] = {
        pair[1], control, route, guard[0], guard[1]};
    nl_state_t *s = state_new(auxiliary);
    if (!s) { int error = errno; close(pair[0]); errno = error; return linux_errno(); }
    s->control->type = (uint32_t)kind;
    hl_open_file_t *of = hl_open_file_create(FD_NETLINK, &netlink_ops,
        LINUX_O_RDWR | ((type & LINUX_SOCK_NONBLOCK) ? LINUX_O_NONBLOCK : 0), s);
    if (!of) { hl_open_file_t temporary = {.state = s}; destroy(&temporary);
               close(pair[0]); return -LINUX_ENOMEM; }
    int installed = hl_fd_install(of, pair[0],
                                  (type & LINUX_SOCK_CLOEXEC) ? LINUX_O_CLOEXEC : 0);
    return installed < 0 ? -LINUX_EMFILE : installed;
}

int hl_netlink_export(hl_open_file_t *of, int fds[HL_NETLINK_AUX_FDS]) {
    nl_state_t *s = of->state;
    const int source[HL_NETLINK_AUX_FDS] = {
        s->peer, s->state, s->route, s->guard[0], s->guard[1]};
    pthread_mutex_lock(&native_lock);
    for (int i = 0; i < HL_NETLINK_AUX_FDS; i++) {
        fds[i] = fcntl(source[i], F_DUPFD_CLOEXEC, 0);
        if (fds[i] >= 0) continue;
        int error = errno;
        for (int j = 0; j < i; j++) close(fds[j]);
        pthread_mutex_unlock(&native_lock);
        errno = error; return -1;
    }
    pthread_mutex_unlock(&native_lock);
    return 0;
}

int hl_netlink_attach(int guest_fd, const int fds[HL_NETLINK_AUX_FDS]) {
    nl_state_t *s = state_new(fds);
    if (!s) return -1;
    int flags = fd_table[guest_fd].linux_flags;
    hl_open_file_t *of = hl_open_file_create(FD_NETLINK, &netlink_ops,
                                              flags & ~LINUX_O_CLOEXEC, s);
    if (!of) { hl_open_file_t temporary = {.state = s}; destroy(&temporary); return -1; }
    hl_descriptor_t *descriptor = hl_descriptor_create(of, fd_to_host(guest_fd),
        flags & LINUX_O_CLOEXEC, FD_NETLINK, NULL);
    if (!descriptor) { hl_open_file_release(of); return -1; }
    pthread_mutex_lock(&fd_lock);
    fd_table[guest_fd].of = of;
    fd_table[guest_fd].desc = descriptor;
    pthread_mutex_unlock(&fd_lock);
    return 0;
}

static uint32_t autobind_locked(nl_state_t *s) {
    uint32_t port = atomic_load(&s->control->port);
    if (!port) {
        uint32_t candidate = (uint32_t)proc_alloc_pid(), zero = 0;
        atomic_compare_exchange_strong(&s->control->port, &zero, candidate);
        port = atomic_load(&s->control->port);
    }
    return port;
}

static uint32_t autobind(nl_state_t *s) {
    if (endpoint_lock(s) < 0) return 0;
    uint32_t port = autobind_locked(s);
    endpoint_unlock(s);
    return port;
}

static int address_read(guest_t *g, uint64_t addr, uint32_t length,
                          nl_address_t *address) {
    if (length < sizeof(*address)) return -LINUX_EINVAL;
    if (guest_read(g, addr, address, sizeof(*address)) < 0) return -LINUX_EFAULT;
    if (address->family != NL_FAMILY) return -LINUX_EAFNOSUPPORT;
    return 0;
}

int64_t hl_netlink_bind(guest_t *g, int fd, uint64_t addr, uint32_t length) {
    nl_address_t address;
    int error = address_read(g, addr, length, &address);
    if (error) return error;
    hl_trace(HL_TRACE_NET, "netlink bind gfd=%d requested_port=%u groups=0x%x",
             fd, address.pid, address.groups);
    if (address.groups & ~NL_GROUPS) return -LINUX_EOPNOTSUPP;
    if (address.pid && address.pid != (uint32_t)proc_get_pid())
        return -LINUX_EOPNOTSUPP;
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    nl_state_t *s = ref.of->state;
    if (endpoint_lock(s) < 0) { hl_fd_put(&ref); return linux_errno(); }
    uint32_t port = atomic_load(&s->control->port);
    if (port && address.pid && address.pid != port) error = -LINUX_EINVAL;
    else if (!port && address.pid) {
        if (reserved_port_guard >= 0) {
            struct pollfd guard = {.fd = reserved_port_guard, .events = POLLIN};
            if (poll(&guard, 1, 0) > 0 && (guard.revents & POLLHUP)) {
                close(reserved_port_guard);
                reserved_port_guard = -1;
            } else error = -LINUX_EADDRINUSE;
        }
        if (!error) {
            reserved_port_guard = fcntl(s->guard[0], F_DUPFD_CLOEXEC, 0);
            if (reserved_port_guard < 0) error = (int)linux_errno();
            else atomic_store(&s->control->port, address.pid);
        }
    } else if (!port) autobind_locked(s);
    if (!error) {
        if (!atomic_load(&s->control->groups)) {
            unsigned char pending[NL_LIMIT];
            while (recv(s->route, pending, sizeof(pending), MSG_DONTWAIT) > 0) {}
        }
        atomic_store(&s->control->groups, address.groups);
    }
    endpoint_unlock(s);
    hl_fd_put(&ref);
    return error;
}

int64_t hl_netlink_connect(guest_t *g, int fd, uint64_t addr, uint32_t length) {
    nl_address_t address;
    int error = address_read(g, addr, length, &address);
    if (error) return error;
    if (address.pid || address.groups) return -LINUX_EPERM;
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    nl_state_t *s = ref.of->state;
    autobind(s);
    atomic_store(&s->control->connected, 1);
    hl_fd_put(&ref);
    return 0;
}

static int address_write(guest_t *g, uint64_t addr, uint64_t length,
                            uint32_t port, uint32_t groups) {
    uint32_t capacity, actual = sizeof(nl_address_t);
    nl_address_t address = {.family = NL_FAMILY, .pid = port, .groups = groups};
    if (guest_read(g, length, &capacity, sizeof(capacity)) < 0)
        return -LINUX_EFAULT;
    if (capacity > actual) capacity = actual;
    if (guest_write(g, addr, &address, capacity) < 0 ||
        guest_write(g, length, &actual, sizeof(actual)) < 0)
        return -LINUX_EFAULT;
    return 0;
}

int64_t hl_netlink_name(guest_t *g, int fd, uint64_t addr, uint64_t length,
                         int peer) {
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    nl_state_t *s = ref.of->state;
    int64_t result = peer && !atomic_load(&s->control->connected)
        ? -LINUX_ENOTCONN
        : address_write(g, addr, length, peer ? 0 : atomic_load(&s->control->port),
                        peer ? 0 : atomic_load(&s->control->groups));
    hl_fd_put(&ref);
    return result;
}

static void attribute(unsigned char *message, size_t *size, uint16_t type,
                         const void *value, size_t length) {
    uint16_t header[2] = {(uint16_t)(length + 4), type};
    memcpy(message + *size, header, sizeof(header));
    memcpy(message + *size + 4, value, length);
    *size += aligned(length + 4);
}

static int append(nl_reply_t *reply, const void *data, size_t length) {
    length = aligned(length);
    if (length > sizeof(reply->data) - reply->size) return -LINUX_ENOBUFS;
    memcpy(reply->data + reply->size, data, length);
    reply->size += length;
    return 0;
}

static uint32_t interface_flags(unsigned int flags) {
    return (flags & 0x3ff) | ((flags & IFF_MULTICAST) ? 0x1000 : 0) |
           ((flags & IFF_RUNNING) ? 0x10000 : 0);
}

static int link_message(nl_reply_t *reply, const nl_header_t *request,
                           uint32_t port, const struct ifaddrs *ifa) {
    const struct sockaddr_dl *link = (const struct sockaddr_dl *)ifa->ifa_addr;
    unsigned char message[512] = {0};
    nl_header_t *header = (nl_header_t *)message;
    *header = (nl_header_t){.type = 16, .flags = 2,
        .sequence = request->sequence, .pid = port};
    struct { uint8_t family, pad; uint16_t type; int32_t index;
             uint32_t flags, change; } info = {
        .type = (ifa->ifa_flags & IFF_LOOPBACK) ? 772 :
                link->sdl_alen == 6 ? 1 : 65534,
        .index = (int32_t)if_nametoindex(ifa->ifa_name),
        .flags = interface_flags(ifa->ifa_flags), .change = 0xffffffffu};
    memcpy(message + sizeof(*header), &info, sizeof(info));
    size_t size = sizeof(*header) + sizeof(info);
    attribute(message, &size, 3, ifa->ifa_name, strlen(ifa->ifa_name) + 1);
    if (ifa->ifa_flags & IFF_LOOPBACK) {
        const unsigned char loopback[6] = {0};
        attribute(message, &size, 1, loopback, sizeof(loopback));
    } else
        attribute(message, &size, 1, LLADDR(link), link->sdl_alen);
    struct ifreq query = {0};
    snprintf(query.ifr_name, sizeof(query.ifr_name), "%s", ifa->ifa_name);
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock >= 0) {
        if (ioctl(sock, SIOCGIFMTU, &query) == 0) {
            uint32_t mtu = (uint32_t)query.ifr_mtu;
            attribute(message, &size, 4, &mtu, sizeof(mtu));
        }
        close(sock);
    }
    uint8_t state = (ifa->ifa_flags & IFF_RUNNING) ? 6 : 2;
    attribute(message, &size, 16, &state, sizeof(state));
    header->length = (uint32_t)size;
    return append(reply, message, size);
}

static const unsigned char *ip_bytes(const struct sockaddr *address) {
    if (!address) return NULL;
    if (address->sa_family == AF_INET)
        return (const unsigned char *)&((const struct sockaddr_in *)address)->sin_addr;
    if (address->sa_family == AF_INET6)
        return (const unsigned char *)&((const struct sockaddr_in6 *)address)->sin6_addr;
    return NULL;
}

static int address_message(nl_reply_t *reply, const nl_header_t *request,
                              uint32_t port, const struct ifaddrs *ifa) {
    int ipv6 = ifa->ifa_addr->sa_family == AF_INET6;
    size_t bytes = ipv6 ? 16 : 4;
    unsigned char address[16];
    memcpy(address, ip_bytes(ifa->ifa_addr), bytes);
    /* Darwin embeds the interface scope in link-local IPv6 addresses. */
    int link_local = ipv6 && address[0] == 0xfe && (address[1] & 0xc0) == 0x80;
    if (link_local) address[2] = address[3] = 0;
    uint8_t prefix = 0;
    const unsigned char *mask = ip_bytes(ifa->ifa_netmask);
    if (mask) for (size_t i = 0; i < bytes; i++)
        for (unsigned int bit = 0; bit < 8; bit++) prefix += !!(mask[i] & (0x80 >> bit));
    unsigned char message[256] = {0};
    nl_header_t *header = (nl_header_t *)message;
    *header = (nl_header_t){.type = 20, .flags = 2,
        .sequence = request->sequence, .pid = port};
    struct { uint8_t family, prefix, flags, scope; uint32_t index; } info = {
        .family = ipv6 ? 10 : 2, .prefix = prefix, .flags = 0x80,
        .scope = (ifa->ifa_flags & IFF_LOOPBACK) ? 254 : link_local ? 253 : 0,
        .index = if_nametoindex(ifa->ifa_name)};
    memcpy(message + sizeof(*header), &info, sizeof(info));
    size_t size = sizeof(*header) + sizeof(info);
    attribute(message, &size, 1, address, bytes);
    attribute(message, &size, 2, address, bytes);
    if (!ipv6) {
        attribute(message, &size, 3, ifa->ifa_name, strlen(ifa->ifa_name) + 1);
        if ((ifa->ifa_flags & IFF_BROADCAST) && ip_bytes(ifa->ifa_broadaddr))
            attribute(message, &size, 4, ip_bytes(ifa->ifa_broadaddr), bytes);
    }
    header->length = (uint32_t)size;
    return append(reply, message, size);
}

typedef union { struct sockaddr_storage address; unsigned char bytes[256]; } route_address_t;

/* Darwin routing sockaddrs have four-byte alignment, including zero-length
 * default masks. Masks can have an unspecified family and a short length. */
static int route_addresses(const unsigned char *data, size_t length,
                            size_t offset, unsigned int mask,
                            route_address_t addresses[RTAX_MAX]) {
    memset(addresses, 0, RTAX_MAX * sizeof(*addresses));
    for (unsigned int i = 0; i < RTAX_MAX; i++) {
        if (!(mask & (1u << i))) continue;
        if (offset >= length) return -LINUX_EIO;
        size_t size = data[offset], span = size ? aligned(size) : 4;
        if (span > length - offset) return -LINUX_EIO;
        memcpy(addresses[i].bytes, data + offset, size);
        offset += span;
    }
    return 0;
}

static int route_event(nl_state_t *s, const unsigned char *data, size_t size) {
    if (size < 4 || data[2] != RTM_VERSION) return -LINUX_EIO;
    unsigned int index, flags, mask, group;
    size_t offset;
    int link = data[3] == RTM_IFINFO || data[3] == RTM_IFINFO2;
    if (data[3] == RTM_IFINFO && size >= sizeof(struct if_msghdr)) {
        struct if_msghdr header;
        memcpy(&header, data, sizeof(header));
        index = header.ifm_index; flags = (unsigned int)header.ifm_flags;
        mask = (unsigned int)header.ifm_addrs; offset = sizeof(header);
    } else if (data[3] == RTM_IFINFO2 && size >= sizeof(struct if_msghdr2)) {
        struct if_msghdr2 header;
        memcpy(&header, data, sizeof(header));
        index = header.ifm_index; flags = (unsigned int)header.ifm_flags;
        mask = (unsigned int)header.ifm_addrs; offset = sizeof(header);
    } else if ((data[3] == RTM_NEWADDR || data[3] == RTM_DELADDR) &&
               size >= sizeof(struct ifa_msghdr)) {
        struct ifa_msghdr header;
        memcpy(&header, data, sizeof(header));
        index = header.ifam_index; flags = 0;
        mask = (unsigned int)header.ifam_addrs; offset = sizeof(header);
    } else return 0; /* Route/neighbour writes are not exposed to the guest. */
    route_address_t addresses[RTAX_MAX];
    int error = route_addresses(data, size, offset, mask, addresses);
    if (error) return error;
    struct sockaddr *address = (struct sockaddr *)addresses[RTAX_IFA].bytes;
    if (link) group = 1;
    else if (address->sa_family == AF_INET) group = 0x10;
    else if (address->sa_family == AF_INET6) group = 0x100;
    else return 0;
    if (!(atomic_load(&s->control->groups) & group)) return 0;

    char name[IFNAMSIZ] = {0};
    int present = if_indextoname(index, name) != NULL;
    nl_reply_t reply = {0};
    nl_header_t request = {0};
    struct ifaddrs ifa = {.ifa_name = name, .ifa_flags = flags};
    if (link) {
        struct sockaddr_dl *dl = (struct sockaddr_dl *)addresses[RTAX_IFP].bytes;
        size_t base = offsetof(struct sockaddr_dl, sdl_data);
        if (dl->sdl_family == AF_LINK && dl->sdl_len >= base &&
            (size_t)dl->sdl_nlen + dl->sdl_alen <= dl->sdl_len - base &&
            dl->sdl_nlen < sizeof(name)) {
            if (!present) memcpy(name, dl->sdl_data, dl->sdl_nlen);
            ifa.ifa_addr = (struct sockaddr *)dl;
            error = link_message(&reply, &request, 0, &ifa);
        } else {
            struct ifaddrs *interfaces = NULL;
            if (getifaddrs(&interfaces) < 0) return (int)linux_errno();
            for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
                if (!i->ifa_addr || i->ifa_addr->sa_family != AF_LINK ||
                    ((struct sockaddr_dl *)i->ifa_addr)->sdl_index != index) continue;
                ifa.ifa_addr = i->ifa_addr;
                error = link_message(&reply, &request, 0, &ifa);
                break;
            }
            freeifaddrs(interfaces);
            if (!reply.size) {
                /* A removed interface may no longer have a name or address. */
                unsigned char removed[32] = {0};
                nl_header_t header = {.length = sizeof(removed), .type = 17};
                memcpy(removed, &header, sizeof(header));
                error = append(&reply, removed, sizeof(removed));
            }
        }
    } else {
        size_t needed = address->sa_family == AF_INET ? sizeof(struct sockaddr_in)
                                                     : sizeof(struct sockaddr_in6);
        if (address->sa_len < needed || !(mask & RTA_NETMASK))
            return -LINUX_ENOBUFS; /* Consumer must refresh its address dump. */
        struct ifreq query = {0};
        snprintf(query.ifr_name, sizeof(query.ifr_name), "%s", name);
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock >= 0) {
            if (ioctl(sock, SIOCGIFFLAGS, &query) == 0)
                ifa.ifa_flags = (unsigned short)query.ifr_flags;
            close(sock);
        }
        ifa.ifa_addr = address;
        ifa.ifa_netmask = (struct sockaddr *)addresses[RTAX_NETMASK].bytes;
        ifa.ifa_netmask->sa_family = address->sa_family;
        if (mask & RTA_BRD)
            ifa.ifa_broadaddr = (struct sockaddr *)addresses[RTAX_BRD].bytes;
        error = address_message(&reply, &request, 0, &ifa);
    }
    if (error) return error;
    nl_header_t *header = (nl_header_t *)reply.data;
    header->flags = 0;
    header->type = link ? (present ? 16 : 17) : data[3] == RTM_NEWADDR ? 20 : 21;
    memcpy(reply.data + sizeof(*header) + 4, &index, sizeof(index));
    error = enqueue(s, group, 0, reply.data, reply.size);
    hl_trace(HL_TRACE_NET, "netlink event type=%u index=%u group=0x%x error=%d",
             header->type, index, group, error);
    return error;
}

static void route_error(nl_state_t *s, int error) {
    /* If the datagram queue is full, it is already readable. Surface the
     * dropped notification before the next packet so the client can dump. */
    if (enqueue(s, 0, error, NULL, 0) < 0)
        atomic_store(&s->control->error, error);
    hl_trace(HL_TRACE_NET, "netlink observer error=%d", error);
}

static void *observe_routes(void *argument) {
    nl_state_t *s = argument;
    struct pollfd wait[2] = {{.fd = s->route, .events = POLLIN},
                             {.fd = s->stop[0], .events = POLLIN}};
    unsigned char data[NL_LIMIT];
    while (!atomic_load(&s->stopping)) {
        int ready = poll(wait, 2, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (atomic_load(&s->stopping) || wait[1].revents) break;
        if (ready < 0 || (wait[0].revents & (POLLHUP | POLLNVAL))) {
            route_error(s, LINUX_EIO); break;
        }
        if (!wait[0].revents) continue;
        if (endpoint_lock(s) < 0) break;
        ssize_t size = recv(s->route, data, sizeof(data), MSG_DONTWAIT);
        int error = size < 0 ? errno : 0;
        if (size < 0 && error != EAGAIN && error != EINTR)
            route_error(s, error == ENOBUFS ? LINUX_ENOBUFS : LINUX_EIO);
        for (size_t offset = 0; size > 0 && offset < (size_t)size;) {
            uint16_t length;
            if ((size_t)size - offset < sizeof(length)) {
                route_error(s, LINUX_ENOBUFS); break;
            }
            memcpy(&length, data + offset, sizeof(length));
            if (length < 4 || length > (size_t)size - offset) {
                route_error(s, LINUX_ENOBUFS); break;
            }
            if (atomic_load(&s->control->groups)) {
                int result = route_event(s, data + offset, length);
                if (result) route_error(s, LINUX_ENOBUFS);
            }
            offset += length;
        }
        endpoint_unlock(s);
        if (size < 0 && error != EAGAIN && error != EINTR && error != ENOBUFS) break;
    }
    return NULL;
}

static int make_reply(nl_reply_t *reply, const nl_header_t *request,
                         const unsigned char *payload, uint32_t port) {
    int error = 0;
    if (!(request->flags & 1) || (request->type != 18 && request->type != 22) ||
        (request->flags & 0x300) != 0x300 || request->length < 17) {
        error = (request->type & 3) == 0 ? -LINUX_EPERM : -LINUX_EOPNOTSUPP;
    } else {
        struct ifaddrs *interfaces;
        if (getifaddrs(&interfaces) < 0) return linux_errno();
        for (const struct ifaddrs *i = interfaces; i && !error; i = i->ifa_next) {
            if (!i->ifa_addr || strlen(i->ifa_name) >= IFNAMSIZ) continue;
            int family = i->ifa_addr->sa_family;
            if (request->type == 18 && family == AF_LINK)
                error = link_message(reply, request, port, i);
            else if (request->type == 22 && (family == AF_INET || family == AF_INET6) &&
                     (!payload[0] || payload[0] == (family == AF_INET ? 2 : 10)))
                error = address_message(reply, request, port, i);
        }
        freeifaddrs(interfaces);
        if (error) return error;
    }
    unsigned char end[64] = {0};
    nl_header_t header = {.length = error ? 36 : 20, .type = error ? 2 : 3,
        .flags = error ? 0 : 2, .sequence = request->sequence, .pid = port};
    memcpy(end, &header, sizeof(header));
    memcpy(end + sizeof(header), &error, sizeof(error));
    if (error) memcpy(end + 20, request, sizeof(*request));
    return append(reply, end, header.length);
}

static int64_t send_request(nl_state_t *s, const unsigned char *data, size_t length) {
    if (length < sizeof(nl_header_t)) return -LINUX_EINVAL;
    nl_reply_t *reply = calloc(1, sizeof(*reply));
    if (!reply) return -LINUX_ENOMEM;
    uint32_t port = autobind(s);
    int error = 0;
    for (size_t offset = 0; offset < length && !error;) {
        if (length - offset < sizeof(nl_header_t)) { error = -LINUX_EINVAL; break; }
        nl_header_t request;
        memcpy(&request, data + offset, sizeof(request));
        if (request.length < sizeof(request) || request.length > length - offset) {
            error = -LINUX_EINVAL; break;
        }
        error = make_reply(reply, &request, data + offset + sizeof(request), port);
        hl_trace(HL_TRACE_NET, "netlink type=%u seq=%u port=%u reply_bytes=%zu error=%d",
                 request.type, request.sequence, port, reply->size, error);
        offset += aligned(request.length);
    }
    /* Each response is a native datagram, below Darwin's maxdgram limit. */
    for (size_t offset = 0; !error && offset < reply->size;) {
        nl_header_t header;
        memcpy(&header, reply->data + offset, sizeof(header));
        size_t size = aligned(header.length);
        error = enqueue(s, 0, 0, reply->data + offset, size);
        offset += size;
    }
    free(reply);
    return error ? error : (int64_t)length;
}

static int64_t write_packet(hl_open_file_t *of, int host_fd, guest_t *g,
                              uint64_t data, uint64_t length) {
    (void)host_fd;
    if (length > NL_LIMIT) return -LINUX_EMSGSIZE;
    unsigned char *buffer = malloc(length ? (size_t)length : 1);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t result = guest_read(g, data, buffer, (size_t)length) < 0
        ? -LINUX_EFAULT : send_request(of->state, buffer, (size_t)length);
    free(buffer);
    return result;
}

static int64_t gather(guest_t *g, uint64_t vectors, uint64_t count,
                         unsigned char *buffer) {
    if (count > 64) return -LINUX_EMSGSIZE;
    size_t length = 0;
    for (uint64_t i = 0; i < count; i++) {
        linux_iovec_t iov;
        if (guest_read(g, vectors + i * sizeof(iov), &iov, sizeof(iov)) < 0)
            return -LINUX_EFAULT;
        if (iov.iov_len > NL_LIMIT - length) return -LINUX_EMSGSIZE;
        if (guest_read(g, iov.iov_base, buffer + length, iov.iov_len) < 0)
            return -LINUX_EFAULT;
        length += iov.iov_len;
    }
    return (int64_t)length;
}

static int64_t scatter(guest_t *g, const linux_iovec_t *vectors, uint64_t count,
                          const unsigned char *buffer, size_t size) {
    size_t copied = 0;
    for (uint64_t i = 0; i < count && copied < size; i++) {
        size_t bytes = size - copied;
        if (vectors[i].iov_len < bytes) bytes = (size_t)vectors[i].iov_len;
        if (guest_write(g, vectors[i].iov_base, buffer + copied, bytes) < 0)
            return -LINUX_EFAULT;
        copied += bytes;
    }
    return (int64_t)copied;
}

static int64_t write_vectors(hl_open_file_t *of, int host_fd, guest_t *g,
                               uint64_t vectors, int count) {
    (void)host_fd;
    unsigned char *buffer = malloc(NL_LIMIT);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t size = gather(g, vectors, (uint64_t)count, buffer);
    int64_t result = size < 0 ? size : send_request(of->state, buffer, (size_t)size);
    free(buffer);
    return result;
}

static int64_t read_vectors(hl_open_file_t *of, int host_fd, guest_t *g,
                              uint64_t vectors, int count) {
    if (count < 0 || count > 64) return -LINUX_EMSGSIZE;
    linux_iovec_t iovs[64];
    if (guest_read(g, vectors, iovs, (size_t)count * sizeof(*iovs)) < 0)
        return -LINUX_EFAULT;
    unsigned char buffer[2048];
    ssize_t size = receive_packet(of->state, host_fd, buffer, 0, NULL);
    return size < 0 ? size : scatter(g, iovs, (uint64_t)count,
                                              buffer, (size_t)size);
}

int64_t hl_netlink_sendto(guest_t *g, int fd, uint64_t data, uint64_t length,
                           int flags, uint64_t addr, uint32_t addrlen) {
    if (flags & ~(0x40 | 0x4000)) return -LINUX_EOPNOTSUPP;
    if (addr) {
        nl_address_t destination;
        int error = address_read(g, addr, addrlen, &destination);
        if (error) return error;
        if (destination.pid || destination.groups) return -LINUX_EPERM;
    }
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    int64_t result = write_packet(ref.of, ref.host_fd, g, data, length);
    hl_fd_put(&ref);
    return result;
}

int64_t hl_netlink_recvfrom(guest_t *g, int fd, uint64_t data, uint64_t length,
                             int flags, uint64_t addr, uint64_t addrlen) {
    if (flags & ~(2 | 0x20 | 0x40)) return -LINUX_EOPNOTSUPP;
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    unsigned char buffer[2048];
    uint32_t groups = 0;
    ssize_t size = receive_packet(ref.of->state, ref.host_fd, buffer,
                        ((flags & 2) ? MSG_PEEK : 0) |
                        ((flags & 0x40) ? MSG_DONTWAIT : 0), &groups);
    int64_t result = size;
    if (size >= 0) {
        size_t copy = (uint64_t)size < length ? (size_t)size : (size_t)length;
        if (guest_write(g, data, buffer, copy) < 0) result = -LINUX_EFAULT;
        else if (!(flags & 0x20)) result = (int64_t)copy;
        if (result >= 0 && addr) {
            int error = address_write(g, addr, addrlen, 0, groups);
            if (error) result = error;
        }
    }
    hl_fd_put(&ref);
    return result;
}

int64_t hl_netlink_sendmsg(guest_t *g, int fd, uint64_t message, int flags) {
    linux_msghdr_t msg;
    if (guest_read(g, message, &msg, sizeof(msg)) < 0) return -LINUX_EFAULT;
    if (msg.msg_controllen) return -LINUX_EOPNOTSUPP;
    if (msg.msg_iovlen > 64) return -LINUX_EMSGSIZE;
    unsigned char *buffer = malloc(NL_LIMIT);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t size = gather(g, msg.msg_iov, msg.msg_iovlen, buffer);
    size_t length = size < 0 ? 0 : (size_t)size;
    int64_t result = size < 0 ? size : 0;
    if (!result && (flags & ~(0x40 | 0x4000))) result = -LINUX_EOPNOTSUPP;
    if (!result && msg.msg_name) {
        nl_address_t destination;
        result = address_read(g, msg.msg_name, msg.msg_namelen, &destination);
        if (!result && (destination.pid || destination.groups)) result = -LINUX_EPERM;
    }
    hl_fd_ref_t ref;
    if (!result) {
        if (hl_fd_get(fd, &ref) < 0) result = -LINUX_EBADF;
        else { result = send_request(ref.of->state, buffer, length); hl_fd_put(&ref); }
    }
    free(buffer);
    return result;
}

int64_t hl_netlink_recvmsg(guest_t *g, int fd, uint64_t message, int flags) {
    if (flags & ~(2 | 0x20 | 0x40 | 0x40000000)) return -LINUX_EOPNOTSUPP;
    linux_msghdr_t msg;
    if (guest_read(g, message, &msg, sizeof(msg)) < 0) return -LINUX_EFAULT;
    if (msg.msg_iovlen > 64) return -LINUX_EMSGSIZE;
    linux_iovec_t iovs[64];
    if (guest_read(g, msg.msg_iov, iovs, msg.msg_iovlen * sizeof(*iovs)) < 0)
        return -LINUX_EFAULT;
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    unsigned char buffer[2048];
    uint32_t groups = 0;
    ssize_t size = receive_packet(ref.of->state, ref.host_fd, buffer,
                        ((flags & 2) ? MSG_PEEK : 0) |
                        ((flags & 0x40) ? MSG_DONTWAIT : 0), &groups);
    hl_fd_put(&ref);
    if (size < 0) return size;
    int64_t copied = scatter(g, iovs, msg.msg_iovlen, buffer, (size_t)size);
    if (copied < 0) return copied;
    if (msg.msg_name) {
        nl_address_t address = {.family = NL_FAMILY, .groups = groups};
        uint32_t copy = msg.msg_namelen < sizeof(address) ? msg.msg_namelen : sizeof(address);
        if (guest_write(g, msg.msg_name, &address, copy) < 0) return -LINUX_EFAULT;
        msg.msg_namelen = sizeof(address);
    }
    msg.msg_controllen = 0;
    msg.msg_flags = copied < size ? 0x20 : 0;
    if (guest_write(g, message, &msg, sizeof(msg)) < 0) return -LINUX_EFAULT;
    return (flags & 0x20) ? size : (int64_t)copied;
}

int64_t hl_netlink_getopt(guest_t *g, int fd, int level, int option,
                           uint64_t value, uint64_t length) {
    if (!is_netlink(fd)) return -LINUX_EBADF;
    if (level != 1) return -LINUX_ENOPROTOOPT;
    hl_fd_ref_t ref;
    if (hl_fd_get(fd, &ref) < 0) return -LINUX_EBADF;
    nl_state_t *s = ref.of->state;
    int data;
    switch (option) {
    case 3: data = (int)s->control->type; break;
    case 4: data = atomic_exchange(&s->control->error, 0); break;
    case 38: data = 0; break;
    case 39: data = NL_FAMILY; break;
    default: hl_fd_put(&ref); return -LINUX_ENOPROTOOPT;
    }
    hl_fd_put(&ref);
    uint32_t capacity;
    if (guest_read(g, length, &capacity, 4) < 0) return -LINUX_EFAULT;
    if (capacity > sizeof(data)) capacity = sizeof(data);
    if (guest_write(g, value, &data, capacity) < 0 ||
        guest_write(g, length, &capacity, 4) < 0) return -LINUX_EFAULT;
    return 0;
}
