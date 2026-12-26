/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
/* fork_ipc.c — Fork/clone IPC for hl
 *
 * Copyright 2025 Moritz Angermann <moritz@zw3rk.com>, zw3rk pte. ltd.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Implements clone via posix_spawn + IPC state transfer. macOS HVF allows
 * only one VM per process, so fork spawns a new hl process and serializes
 * the full VM state (registers, memory, FDs) over a socketpair.
 */
#include "fork_ipc.h"
#include "video.h"
#include "device.h"   /* hl_device_node_index/by_index */
#include "syscall_proc.h"
#include "syscall_internal.h" /* fd_table, FD_TABLE_SIZE */
#include "syscall.h"         /* syscall_init, FD_CLOSED, FD_STDIO, etc. */
#include "syscall_signal.h"  /* signal_get_state, signal_set_state, signal_state_t */
#include "syscall_poll.h"    /* wakeup_pipe_signal */
#include "hv_util.h"         /* HV_CHECK, SCTLR_* constants */
#include "guest.h"           /* guest_t, guest_init, guest_destroy, guest_get_used_regions, etc. */
#include "thread.h"          /* thread_alloc, thread_alloc_sp_el1, current_thread */
#include "vdso.h"            /* vdso_build, vdso_publisher_start/stop */
#include "syscall_shm.h"     /* hl_shm_fork_export/import */
#include "syscall_net.h"
#include "seqpacket.h"
#include "netlink.h"
#include "file_mmap.h"
#include "futex.h"           /* futex_wake_one */
#include "fd_object.h"
#include "audio_oss.h"
#include "audio.h"           /* hl_audio_backend_name */
#include "vfs.h"
#include "trace.h"
#include "gdb_stub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <sys/spawn.h>          /* POSIX_SPAWN_CLOEXEC_DEFAULT (macOS extension) */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/clonefile.h>
#include <time.h>
#include <dirent.h>             /* fdopendir, for DIR* reconstruction in child */
#include <sys/wait.h>
#include <mach-o/dyld.h>
#include <mach/vm_page_size.h>

/* ---------- IPC Protocol for fork ---------- */

/* Magic values for IPC frame delimiters */
#define IPC_MAGIC_HEADER  0x484C464BU  /* "HLFK" */
#define IPC_MAGIC_SENTINEL 0x484C4F4BU /* "HLOK" */
#define IPC_VERSION       19           /* v19: high guest RAM at start of backing file */
#define IPC_FD_HAS_OBJECT 1            /* ipc_fd_entry_t.pad: synthetic open-file follows */
#define IPC_FD_RECREATE_EPOLL 2        /* ipc_fd_entry_t.pad: epoll state follows */
#define IPC_FD_MMAP_BACKING 4         /* regular fd has an internal HVF handle */

static int vfork_notify_fd = -1;
static int inherited_snapshot;

int fork_prepare_exec(guest_t *g) {
    /* An ordinary fork owns an APFS snapshot. Clearing its inherited mappings
     * on exec would dirty every page of the parent image. Discard the snapshot
     * as a unit, but never replace host_base under another guest thread.
     * vfork must detach, and anonymous guests need backing for later forks. */
    if (g->is_rosetta) return 0;
    if (vfork_notify_fd < 0 && g->shm_fd >= 0 &&
        (!inherited_snapshot || thread_active_count() != 1)) return 0;
    int backing;
    void *memory = guest_create_backing(g->guest_size, &backing);
    if (memory == MAP_FAILED) return -1;
    /* The time publisher writes through host_base even in a fork child.
     * Join it before unmapping. The new image starts it after building vDSO.
     * Restore all stage-2 overlays while the original backing is still valid. */
    vdso_publisher_stop();
    hl_shm_detach_all(g);
    hl_file_mmap_clear(g);
    HV_CHECK(hv_vm_unmap(GUEST_IPA_BASE, g->guest_size));
    HV_CHECK(hv_vm_map(memory, GUEST_IPA_BASE, g->guest_size,
                       HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC));
    munmap(g->host_base, g->guest_size);
    g->host_base = memory;
    if (g->shm_fd >= 0) close(g->shm_fd);
    g->shm_fd = backing;
    inherited_snapshot = 0;
    /* Fresh memory is already zero; do not fault in the old image's pages. */
    guest_region_clear(g);
    if (vfork_notify_fd >= 0) close(vfork_notify_fd);
    vfork_notify_fd = -1;
    return 0;
}

/* IPC header: sent first over socketpair */
typedef struct {
    uint32_t magic;
    uint32_t version;        /* Protocol version for forward compatibility */
    uint32_t ipa_bits;       /* IPA width for HVF VM (e.g., 36, 40, 48) */
    uint32_t has_shm;        /* 0: copied, 1: file snapshot, 2: shared vfork */
    int64_t  child_pid;
    int64_t  parent_pid;
    /* Guest state */
    uint64_t guest_size;     /* IPA-derived address space size (child must match) */
    uint64_t brk_base;
    uint64_t brk_current;
    uint64_t stack_base;     /* Dynamic stack position (v4+) */
    uint64_t stack_top;      /* Dynamic stack top */
    uint64_t mmap_next;
    uint64_t mmap_end;
    uint64_t pt_pool_next;
    uint64_t ttbr0;
    /* Rosetta state (v3+) */
    uint32_t is_rosetta;     /* Non-zero when running x86_64 via rosetta */
    uint32_t pad;
    uint64_t ttbr1;          /* TTBR1 value for kernel VA page tables */
    uint64_t kbuf_gpa;       /* GPA of kernel VA buffer in primary region */
    uint64_t mmap_rx_next;   /* RX mmap high-water mark */
    uint64_t mmap_rx_end;    /* Current RX mmap limit */
    /* Rosetta placement (survives guest_reset for execve re-setup) */
    uint64_t rosetta_guest_base; /* GPA in primary buffer where rosetta is loaded */
    uint64_t rosetta_va_base;    /* High VA start (e.g. 0x800000000000) */
    uint64_t rosetta_size;       /* 2MB-aligned total rosetta span */
} ipc_header_t;

/* IPC register state */
typedef struct {
    uint64_t elr_el1;
    uint64_t sp_el0;
    uint64_t spsr_el1;
    uint64_t vbar_el1;
    uint64_t ttbr0_el1;
    uint64_t sctlr_el1;
    uint64_t tcr_el1;
    uint64_t mair_el1;
    uint64_t cpacr_el1;
    uint64_t tpidr_el0;
    uint64_t sp_el1;
    uint64_t ttbr1_el1;  /* Kernel VA page tables (rosetta mode) */
    uint64_t x[31];
} ipc_registers_t;

/* IPC memory region header */
typedef struct {
    uint64_t offset;
    uint64_t size;
} ipc_region_header_t;

/* IPC FD entry */
typedef struct {
    int32_t guest_fd;
    int32_t type;
    int32_t linux_flags;
    int32_t pad;
} ipc_fd_entry_t;

typedef struct {
    int32_t epfd;
    uint32_t num_regs;
} ipc_epoll_header_t;

/* ---------- IPC I/O helpers ---------- */

/* Write exactly len bytes to fd (retry on EINTR/short writes) */
static int ipc_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

/* Read exactly len bytes from fd (retry on EINTR/short reads) */
static int ipc_read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

/* Darwin rejects kqueue descriptors in SCM_RIGHTS messages.  Send their
 * semantic state separately so the child can create a fresh kqueue and replay
 * the inherited Linux epoll interest list against its received descriptors. */
static int send_epoll_states(int sock, const ipc_fd_entry_t *fd_entries,
                             uint32_t num_fds) {
    uint32_t num_epolls = 0;
    for (uint32_t i = 0; i < num_fds; i++) {
        if (fd_entries[i].type == FD_EPOLL &&
            (fd_entries[i].pad & IPC_FD_RECREATE_EPOLL))
            num_epolls++;
    }
    if (ipc_write_all(sock, &num_epolls, sizeof(num_epolls)) < 0)
        return -1;
    if (num_epolls == 0) return 0;

    hl_epoll_fork_reg_t *regs =
        calloc(FD_TABLE_SIZE, sizeof(*regs));
    if (!regs) return -1;

    int result = 0;
    for (uint32_t i = 0; i < num_fds; i++) {
        if (fd_entries[i].type != FD_EPOLL ||
            !(fd_entries[i].pad & IPC_FD_RECREATE_EPOLL))
            continue;

        int nregs = hl_epoll_fork_export(fd_entries[i].guest_fd, regs,
                                         FD_TABLE_SIZE);
        if (nregs < 0) {
            result = -1;
            break;
        }
        ipc_epoll_header_t header = {
            .epfd = fd_entries[i].guest_fd,
            .num_regs = (uint32_t)nregs,
        };
        if (ipc_write_all(sock, &header, sizeof(header)) < 0 ||
            (nregs > 0 && ipc_write_all(sock, regs,
                                        (size_t)nregs * sizeof(*regs)) < 0)) {
            result = -1;
            break;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "export epoll gfd=%d registrations=%d",
                     header.epfd, nregs);
    }

    free(regs);
    return result;
}

static int receive_epoll_states(int sock) {
    uint32_t num_epolls = 0;
    if (ipc_read_all(sock, &num_epolls, sizeof(num_epolls)) < 0 ||
        num_epolls > FD_TABLE_SIZE)
        return -1;
    if (num_epolls == 0) return 0;

    hl_epoll_fork_reg_t *regs =
        calloc(FD_TABLE_SIZE, sizeof(*regs));
    if (!regs) return -1;

    int result = 0;
    for (uint32_t i = 0; i < num_epolls; i++) {
        ipc_epoll_header_t header;
        if (ipc_read_all(sock, &header, sizeof(header)) < 0 ||
            header.epfd < 0 || header.epfd >= FD_TABLE_SIZE ||
            header.num_regs > FD_TABLE_SIZE ||
            (header.num_regs > 0 &&
             ipc_read_all(sock, regs,
                          (size_t)header.num_regs * sizeof(*regs)) < 0) ||
            hl_epoll_fork_import(header.epfd, regs,
                                 (int)header.num_regs) < 0) {
            result = -1;
            break;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "import epoll gfd=%d registrations=%u",
                     header.epfd, header.num_regs);
    }

    free(regs);
    return result;
}

/* A large table does not fit in one Darwin SCM_RIGHTS control message.
 * Both peers know the exact count (including auxiliary handles) and use
 * one data byte per batch to keep rights aligned on the stream socket.
 * Wait until the receiver has consumed all preceding data before each
 * batch. Even one descriptor can hit EMSGSIZE behind queued map data. */
#define IPC_RIGHTS_BATCH 64
typedef union {
    struct cmsghdr align;
    unsigned char bytes[CMSG_SPACE(IPC_RIGHTS_BATCH * sizeof(int))];
} ipc_rights_t;

static int send_fds(int sock, const int *fds, int count) {
    char marker = 'F';
    struct iovec iov = { .iov_base = &marker, .iov_len = 1 };
    while (count > 0) {
        char ready;
        if (ipc_read_all(sock, &ready, 1) < 0 || ready != 'A') return -1;
        int batch = count < IPC_RIGHTS_BATCH ? count : IPC_RIGHTS_BATCH;
        ipc_rights_t control = {0};
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
            .msg_control = control.bytes,
            .msg_controllen = CMSG_SPACE(batch * sizeof(int)) };
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(batch * sizeof(int));
        memcpy(CMSG_DATA(cmsg), fds, batch * sizeof(int));
        ssize_t n;
        do { n = sendmsg(sock, &msg, 0); } while (n < 0 && errno == EINTR);
        if (n != 1) {
            fprintf(stderr, "hl: fork: SCM_RIGHTS send failed, %d of %d remaining: %s\n",
                    batch, count, n < 0 ? strerror(errno) : "short write");
            return -1;
        }
        fds += batch;
        count -= batch;
    }
    return 0;
}

/* On failure no descriptors from this transfer remain owned by the caller. */
static int recv_fds(int sock, int *fds, int count) {
    int received = 0;
    while (received < count) {
        if (ipc_write_all(sock, "A", 1) < 0) goto fail;
        int batch = count - received;
        if (batch > IPC_RIGHTS_BATCH) batch = IPC_RIGHTS_BATCH;
        char marker;
        struct iovec iov = { .iov_base = &marker, .iov_len = 1 };
        ipc_rights_t control = {0};
        struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
            .msg_control = control.bytes,
            .msg_controllen = CMSG_SPACE(batch * sizeof(int)) };
        ssize_t n;
        do { n = recvmsg(sock, &msg, 0); } while (n < 0 && errno == EINTR);
        if (n != 1) {
            fprintf(stderr, "hl: fork-child: received %d of %d handles: %s\n",
                    received, count, n < 0 ? strerror(errno) : "EOF");
            goto fail;
        }
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        if (!cmsg || cmsg->cmsg_level != SOL_SOCKET ||
            cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len < CMSG_LEN(0) ||
            cmsg->cmsg_len > msg.msg_controllen) goto fail;
        size_t size = cmsg->cmsg_len - CMSG_LEN(0);
        if (size > batch * sizeof(int)) goto fail;
        memcpy(fds + received, CMSG_DATA(cmsg), size);
        received += (int)(size / sizeof(int));
        if (marker != 'F' || (msg.msg_flags & MSG_CTRUNC) ||
            size != batch * sizeof(int)) goto fail;
    }
    return 0;
fail:
    for (int i = 0; i < received; i++) close(fds[i]);
    return -1;
}

/* The snapshot owns one descriptor per view. Transfer them as one table
 * in list order so the existing bounded rights batches also cover tiles. */
static int send_file_maps(int sock, const hl_file_map_t *maps) {
    uint32_t count = 0;
    for (const hl_file_map_t *m = maps; m; m = m->next) count++;
    if (ipc_write_all(sock, &count, sizeof(count)) < 0) return -1;
    if (!count) return 0;
    int *fds = malloc(count * sizeof(*fds));
    if (!fds) return -1;
    uint32_t i = 0;
    for (const hl_file_map_t *m = maps; m; m = m->next) fds[i++] = m->fd;
    int rc = send_fds(sock, fds, (int)count);
    free(fds);
    for (const hl_file_map_t *m = maps; rc == 0 && m; m = m->next) {
        rc = ipc_write_all(sock, &m->record, sizeof(m->record));
        if (rc == 0)
            rc = ipc_write_all(sock, m->live, m->record.length / 4096);
    }
    return rc;
}

static int recv_file_maps(int sock, guest_t *g) {
    uint32_t count;
    /* Every view occupies at least one host page of the IPA band. */
    if (ipc_read_all(sock, &count, sizeof(count)) < 0 ||
        count > HL_FILE_MAP_BYTES / vm_page_size) return -1;
    if (!count) return 0;
    int *fds = malloc(count * sizeof(*fds));
    if (!fds) return -1;
    if (recv_fds(sock, fds, (int)count) < 0) {
        free(fds);
        return -1;
    }
    uint32_t i = 0;
    while (i < count) {
        hl_file_map_record_t r;
        if (ipc_read_all(sock, &r, sizeof(r)) < 0 || !r.length ||
            (r.length & 4095) || r.length > HL_FILE_MAP_BYTES) goto fail;
        size_t pages = r.length / 4096;
        unsigned char *live = malloc(pages);
        if (!live) goto fail;
        int rc = ipc_read_all(sock, live, pages);
        /* Import consumes its descriptor even on failure. */
        if (rc == 0) rc = hl_file_mmap_import(g, &r, fds[i++], live);
        free(live);
        if (rc < 0) goto fail;
    }
    free(fds);
    return 0;
fail:
    while (i < count) close(fds[i++]);
    free(fds);
    return -1;
}

/* ---------- fork_child_main ---------- */

int fork_child_main(int ipc_fd, int verbose, int timeout_sec) {
    /* Step 1: Read IPC header */
    ipc_header_t hdr;
    if (ipc_read_all(ipc_fd, &hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read header\n");
        return 1;
    }
    if (hdr.magic != IPC_MAGIC_HEADER) {
        fprintf(stderr, "hl: fork-child: bad magic 0x%x\n", hdr.magic);
        return 1;
    }
    if (hdr.version != IPC_VERSION) {
        fprintf(stderr, "hl: fork-child: IPC version mismatch "
                "(got %u, expected %u)\n", hdr.version, IPC_VERSION);
        return 1;
    }

    if (verbose)
        fprintf(stderr, "hl: fork-child: pid=%lld ppid=%lld\n",
                (long long)hdr.child_pid, (long long)hdr.parent_pid);

    /* Set process identity via accessor (static state lives in syscall_proc.c) */
    proc_set_identity(hdr.child_pid, hdr.parent_pid);
    int allocator_fd;
    if (recv_fds(ipc_fd, &allocator_fd, 1) < 0) {
        fprintf(stderr, "hl: fork-child: failed to receive PID allocator\n");
        return 1;
    }
    if (proc_pid_allocator_import(allocator_fd) < 0) {
        fprintf(stderr, "hl: fork-child: failed to import PID allocator\n");
        return 1;
    }
    hl_trace(HL_TRACE_FORK, "identity guest_pid=%lld guest_ppid=%lld",
             (long long)hdr.child_pid, (long long)hdr.parent_pid);

    /* Step 2: Create guest VM — COW path (shm) or legacy path (region copy) */
    guest_t g;

    if (hdr.has_shm) {
        /* Ordinary fork receives an independent APFS snapshot. vfork
         * receives the parent's backing until exec or exit. */
        int shm_fd = -1;
        if (recv_fds(ipc_fd, &shm_fd, 1) < 0) {
            fprintf(stderr, "hl: fork-child: failed to receive shm fd\n");
            close(ipc_fd);
            return 1;
        }
        if (guest_init_from_shm(&g, shm_fd, hdr.guest_size, hdr.ipa_bits,
                                hdr.has_shm == 2) < 0) {
            fprintf(stderr, "hl: fork-child: guest_init_from_shm failed\n");
            close(ipc_fd);
            return 1;
        }
        if (verbose)
            fprintf(stderr, "hl: fork-child: COW fork via shm fd\n");
    } else {
        /* Legacy path: allocate fresh guest memory and receive regions */
        if (guest_init(&g, hdr.guest_size, hdr.ipa_bits, (int)hdr.is_rosetta) < 0) {
            fprintf(stderr, "hl: fork-child: failed to init guest\n");
            close(ipc_fd);
            return 1;
        }
    }

    /* Restore guest allocation state */
    g.brk_base = hdr.brk_base;
    g.brk_current = hdr.brk_current;
    g.stack_base = hdr.stack_base;
    g.stack_top = hdr.stack_top;
    g.mmap_next = hdr.mmap_next;
    g.mmap_end = hdr.mmap_end;
    g.pt_pool_next = hdr.pt_pool_next;
    g.ttbr0 = hdr.ttbr0;

    /* Restore rosetta state */
    g.is_rosetta = (int)hdr.is_rosetta;
    g.ttbr1 = hdr.ttbr1;
    g.kbuf_gpa = hdr.kbuf_gpa;
    g.mmap_rx_next = hdr.mmap_rx_next;
    g.mmap_rx_end = hdr.mmap_rx_end;
    g.rosetta_guest_base = hdr.rosetta_guest_base;
    g.rosetta_va_base    = hdr.rosetta_va_base;
    g.rosetta_size       = hdr.rosetta_size;
    g.verbose            = verbose;
    if (g.kbuf_gpa != 0)
        g.kbuf_base = (uint8_t *)g.host_base + g.kbuf_gpa;

    /* Step 3: Read registers */
    ipc_registers_t regs;
    if (ipc_read_all(ipc_fd, &regs, sizeof(regs)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read registers\n");
        guest_destroy(&g);
        return 1;
    }

    /* Step 4: Read memory regions (0 regions in COW path) */
    uint32_t num_regions;
    if (ipc_read_all(ipc_fd, &num_regions, sizeof(num_regions)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read region count\n");
        guest_destroy(&g);
        return 1;
    }

    if (verbose && num_regions > 0)
        fprintf(stderr, "hl: fork-child: receiving %u memory regions\n",
                num_regions);

    for (uint32_t i = 0; i < num_regions; i++) {
        ipc_region_header_t rhdr;
        if (ipc_read_all(ipc_fd, &rhdr, sizeof(rhdr)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read region header\n");
            guest_destroy(&g);
            return 1;
        }

        if (rhdr.offset > g.guest_size ||
            rhdr.size > g.guest_size - rhdr.offset) {
            fprintf(stderr, "hl: fork-child: region out of bounds\n");
            guest_destroy(&g);
            return 1;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "receive region=%u offset=0x%llx bytes=%llu",
                     i, (unsigned long long)rhdr.offset,
                     (unsigned long long)rhdr.size);

        /* Read region data in chunks */
        uint8_t *dst = (uint8_t *)g.host_base + rhdr.offset;
        size_t remaining = rhdr.size;
        while (remaining > 0) {
            size_t chunk = remaining > ((size_t)1024 * 1024) ? ((size_t)1024 * 1024) : remaining;
            if (ipc_read_all(ipc_fd, dst, chunk) < 0) {
                fprintf(stderr, "hl: fork-child: failed to read region data\n");
                guest_destroy(&g);
                return 1;
            }
            dst += chunk;
            remaining -= chunk;
            if (hl_trace_on(HL_TRACE_FORK) &&
                ((rhdr.size - remaining) % (64 * 1024 * 1024) == 0 ||
                 remaining == 0))
                hl_trace(HL_TRACE_FORK, "received region=%u bytes=%llu/%llu",
                         i, (unsigned long long)(rhdr.size - remaining),
                         (unsigned long long)rhdr.size);
        }

        if (verbose)
            fprintf(stderr, "hl: fork-child: region %u: offset=0x%llx size=0x%llx\n",
                    i, (unsigned long long)rhdr.offset,
                    (unsigned long long)rhdr.size);
    }

    /* Step 5: Read FD table */
    uint32_t num_fds;
    if (ipc_read_all(ipc_fd, &num_fds, sizeof(num_fds)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read fd count\n");
        guest_destroy(&g);
        return 1;
    }

    /* Initialize our FD table and reset mmap gap-finder hints
     * (parent's gap hints are stale for the child's allocator). */
    syscall_init();
    mmap_reset_hints();

    /* Validate num_fds to prevent integer overflow in multiplication
     * and allocation of unreasonably large buffers from malformed IPC. */
    if (num_fds > FD_TABLE_SIZE) {
        fprintf(stderr, "hl: fork-child: num_fds %u exceeds FD_TABLE_SIZE\n",
                num_fds);
        guest_destroy(&g);
        return 1;
    }

    if (num_fds > 0) {
        ipc_fd_entry_t *fd_entries = calloc(num_fds, sizeof(ipc_fd_entry_t));
        if (!fd_entries) {
            guest_destroy(&g);
            return 1;
        }

        if (ipc_read_all(ipc_fd, fd_entries, num_fds * sizeof(ipc_fd_entry_t)) < 0) {
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        /* Native endpoints first, then auxiliary handles in entry order. */
        uint32_t num_host_fds = num_fds;
        for (uint32_t i = 0; i < num_fds; i++) {
            if (fd_entries[i].type == FD_SEQPACKET ||
                (fd_entries[i].type == FD_REGULAR &&
                 (fd_entries[i].pad & IPC_FD_MMAP_BACKING))) num_host_fds++;
            if (fd_entries[i].type == FD_NETLINK) num_host_fds += HL_NETLINK_AUX_FDS;
        }
        int *host_fds = calloc(num_host_fds, sizeof(int));
        if (!host_fds) {
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        if (recv_fds(ipc_fd, host_fds, (int)num_host_fds) < 0) {
            fprintf(stderr, "hl: fork-child: failed to receive fds\n");
            free(host_fds);
            free(fd_entries);
            guest_destroy(&g);
            return 1;
        }

        /* Populate fd_table.  Parent sends fd_entries and host_fds in
         * 1:1 correspondence — each entry at index i has its host FD
         * at host_fds[i] (STDIO entries include their FD too, but we
         * use the child's existing stdio instead).
         * IPC_FD_HAS_OBJECT / IPC_FD_RECREATE_EPOLL mark placeholders whose
         * process-local host state is recreated after SCM_RIGHTS. */
        uint32_t state_index = num_fds;
        for (uint32_t i = 0; i < num_fds; i++) {
            int gfd = fd_entries[i].guest_fd;
            if (gfd < 0 || gfd >= FD_TABLE_SIZE) continue;

            if (fd_entries[i].type == FD_STDIO) {
                /* stdio fds are already set up by syscall_init.
                 * Close the received fd — SCM_RIGHTS created a new fd
                 * in the child, but we use the child's own stdio. */
                close(host_fds[i]);
                fd_table[gfd].linux_flags = fd_entries[i].linux_flags;
            } else {
                int recreate_object =
                    fd_entries[i].type != FD_DEVICE &&
                    (fd_entries[i].pad & IPC_FD_HAS_OBJECT);
                int recreate_epoll =
                    fd_entries[i].type == FD_EPOLL &&
                    (fd_entries[i].pad & IPC_FD_RECREATE_EPOLL);
                if (recreate_object || recreate_epoll) {
                    /* Placeholder only — close; a later semantic import fills
                     * the slot with process-local host state. */
                    close(host_fds[i]);
                    /* Temporarily mark slot used so bitmap stays consistent;
                     * import will fd_alloc_at again. */
                    fd_alloc_at(gfd, fd_entries[i].type, -1);
                    fd_table[gfd].linux_flags = fd_entries[i].linux_flags;
                } else {
                    /* Use fd_alloc_at to properly update the bitmap.
                     * Without this, fd_alloc() would see these slots as
                     * free and overwrite them on the first allocation. */
                    fd_alloc_at(gfd, fd_entries[i].type,
                                fd_entries[i].type == FD_VIRTUAL_DIR
                                ? -1 : host_fds[i]);
                    fd_table[gfd].linux_flags = fd_entries[i].linux_flags;
                    if (fd_entries[i].type == FD_VIDEO &&
                        hl_video_import(gfd, host_fds[i], fd_entries[i].linux_flags) < 0) {
                        free(host_fds);
                        free(fd_entries);
                        guest_destroy(&g);
                        return 1;
                    }
                    if (fd_entries[i].type == FD_VIRTUAL_DIR) {
                        fd_table[gfd].dir = hl_vdir_import(host_fds[i]);
                        if (!fd_table[gfd].dir) {
                            fprintf(stderr, "hl: fork-child: directory import failed\n");
                            free(host_fds);
                            free(fd_entries);
                            guest_destroy(&g);
                            return 1;
                        }
                    }
                    if (fd_entries[i].type == FD_SEQPACKET &&
                        hl_seqpacket_attach_state(gfd,
                                                  host_fds[state_index++]) < 0) {
                        fprintf(stderr, "hl: fork-child: seqpacket state import failed\n");
                        free(host_fds);
                        free(fd_entries);
                        guest_destroy(&g);
                        return 1;
                    }
                    if (fd_entries[i].type == FD_NETLINK) {
                        int auxiliary[HL_NETLINK_AUX_FDS];
                        for (int j = 0; j < HL_NETLINK_AUX_FDS; j++)
                            auxiliary[j] = host_fds[state_index++];
                        if (hl_netlink_attach(gfd, auxiliary) < 0) {
                            fprintf(stderr, "hl: fork-child: netlink state import failed\n");
                            free(host_fds);
                            free(fd_entries);
                            guest_destroy(&g);
                            return 1;
                        }
                    }
                    if (fd_entries[i].type == FD_REGULAR &&
                        (fd_entries[i].pad & IPC_FD_MMAP_BACKING) &&
                        hl_file_mmap_attach_fd(gfd, host_fds[state_index++]) < 0) {
                        fprintf(stderr, "hl: fork-child: mmap backing import failed\n");
                        free(host_fds);
                        free(fd_entries);
                        guest_destroy(&g);
                        return 1;
                    }

                    /* Re-derive FD_DEVICE's registry pointer from the index
                     * carried in pad, so fstat keeps the Linux numbers (V6). */
                    if (fd_entries[i].type == FD_DEVICE)
                        fd_table[gfd].dir =
                            (void *)hl_device_node_by_index(fd_entries[i].pad);

                    /* Reconstruct DIR* for directory FDs. The parent's DIR*
                     * pointer is meaningless in the child's address space.
                     * fdopendir() takes ownership of the fd, so dup() first
                     * to keep the original host_fd usable for other ops. */
                    if (fd_entries[i].type == FD_DIR) {
                        int dir_fd = dup(host_fds[i]);
                        if (dir_fd >= 0) {
                            DIR *dir = fdopendir(dir_fd);
                            if (dir) {
                                fd_table[gfd].dir = dir;
                            } else {
                                close(dir_fd);
                                fprintf(stderr, "hl: fork-child: fdopendir "
                                        "failed for gfd %d\n", gfd);
                            }
                        } else {
                            fprintf(stderr, "hl: fork-child: dup failed for "
                                    "DIR gfd %d: %s\n", gfd, strerror(errno));
                        }
                    }
                }
            }
        }

        free(host_fds);
        free(fd_entries);
    }

    /* IPC v5: open-file object records (OSS recreate-empty). Always present. */
    {
        uint32_t num_objects = 0;
        if (ipc_read_all(ipc_fd, &num_objects, sizeof(num_objects)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read object count\n");
            guest_destroy(&g);
            return 1;
        }
        for (uint32_t oi = 0; oi < num_objects; oi++) {
            int32_t gfd = -1;
            hl_fork_object_record_t rec;
            if (ipc_read_all(ipc_fd, &gfd, sizeof(gfd)) < 0 ||
                ipc_read_all(ipc_fd, &rec, sizeof(rec)) < 0) {
                fprintf(stderr, "hl: fork-child: failed to read object %u\n", oi);
                guest_destroy(&g);
                return 1;
            }
            if (gfd < 0 || gfd >= FD_TABLE_SIZE) continue;

            hl_open_file_t *of = NULL;
            if (hl_oss_fd_needs_recreate((int)rec.kind))
                of = hl_oss_fork_import(&rec);
            if (!of) {
                fprintf(stderr, "hl: fork-child: fork_import failed gfd=%d kind=%u\n",
                        gfd, rec.kind);
                continue;
            }
            int host_alias = -1;
            if (of->ops && of->ops->poll_host_fd) {
                int pfd = of->ops->poll_host_fd(of, -1);
                if (pfd >= 0) host_alias = dup(pfd);
            }

            uint32_t fdflags = 0;
            if (fd_table[gfd].linux_flags & LINUX_O_CLOEXEC)
                fdflags = LINUX_O_CLOEXEC;
            hl_descriptor_t *d = hl_descriptor_create(of, host_alias, fdflags,
                                                      of->kind, NULL);
            if (!d) {
                hl_open_file_release(of);
                if (host_alias >= 0) close(host_alias);
                continue;
            }
            pthread_mutex_lock(&fd_lock);
            fd_table[gfd].desc = d;
            fd_table[gfd].of = of;
            fd_table[gfd].type = of->kind;
            fd_table[gfd].host_fd = host_alias;
            fd_table[gfd].linux_flags = (int)(fdflags |
                (int)atomic_load(&of->status_flags));
            pthread_mutex_unlock(&fd_lock);

            if (hl_trace_on(HL_TRACE_FORK))
                hl_trace(HL_TRACE_FORK,
                         "import gfd=%d kind=%d policy=recreate-empty of=%llu",
                         gfd, of->kind, (unsigned long long)of->object_id);
        }
    }

    /* IPC v7: recreate process-local kqueues and their Linux epoll watches. */
    if (receive_epoll_states(ipc_fd) < 0) {
        fprintf(stderr, "hl: fork-child: failed to recreate epoll state\n");
        guest_destroy(&g);
        return 1;
    }

    /* Step 6: Read process info (cwd + umask) */
    char cwd[LINUX_PATH_MAX];
    uint32_t umask_val;
    if (ipc_read_all(ipc_fd, cwd, sizeof(cwd)) < 0 ||
        ipc_read_all(ipc_fd, &umask_val, sizeof(umask_val)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read process info\n");
        guest_destroy(&g);
        return 1;
    }

    /* VFS config reconstruction */
    {
        hl_vfs_t vfs_snap;
        if (ipc_read_all(ipc_fd, &vfs_snap, sizeof(vfs_snap)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read VFS config\n");
            guest_destroy(&g);
            return 1;
        }
        hl_vfs_fork_import(&vfs_snap);
        hl_video_register();
    }

    /* SysV SHM segments: re-attach the same shmids and restore the Stage-2
     * override so the inherited guest page tables resolve to shared memory. */
    {
        int32_t nshm = 0;
        if (ipc_read_all(ipc_fd, &nshm, sizeof(nshm)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read SHM count\n");
            guest_destroy(&g);
            return 1;
        }
        if (nshm < 0 || nshm > hl_shm_fork_max()) {
            fprintf(stderr, "hl: fork-child: bad SHM count %d\n", nshm);
            guest_destroy(&g);
            return 1;
        }
        if (nshm > 0) {
            hl_shm_fork_rec_t *recs =
                calloc((size_t)nshm, sizeof(*recs));
            if (!recs) { guest_destroy(&g); return 1; }
            if (ipc_read_all(ipc_fd, recs,
                             (size_t)nshm * sizeof(*recs)) < 0) {
                fprintf(stderr, "hl: fork-child: failed to read SHM recs\n");
                free(recs);
                guest_destroy(&g);
                return 1;
            }
            hl_shm_fork_import(&g, recs, nshm);
            free(recs);
        }
    }

    if (recv_file_maps(ipc_fd, &g) < 0) {
        fprintf(stderr, "hl: fork-child: shared file import failed\n");
        guest_destroy(&g);
        return 1;
    }

    if (hl_vfs_mode() == HL_FS_ROOTED) {
        if (cwd[0] != '\0')
            hl_vfs_set_cwd(cwd);
        /* never host chdir in rooted mode */
    } else if (cwd[0] != '\0') {
        chdir(cwd);
    }
    umask((mode_t)umask_val);

    /* Step 6a: Read sysroot path */
    char sysroot_ipc[LINUX_PATH_MAX];
    if (ipc_read_all(ipc_fd, sysroot_ipc, sizeof(sysroot_ipc)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read sysroot\n");
        guest_destroy(&g);
        return 1;
    }
    if (sysroot_ipc[0] != '\0')
        proc_set_sysroot(sysroot_ipc);

    /* Step 6a2: Read ELF path (/proc/self/exe) and hl path (rosettad) */
    char elf_path_ipc[LINUX_PATH_MAX];
    if (ipc_read_all(ipc_fd, elf_path_ipc, sizeof(elf_path_ipc)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read elf path\n");
        guest_destroy(&g);
        return 1;
    }
    if (elf_path_ipc[0] != '\0')
        proc_set_elf_path(elf_path_ipc);

    char hl_path_ipc[LINUX_PATH_MAX];
    if (ipc_read_all(ipc_fd, hl_path_ipc, sizeof(hl_path_ipc)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read hl path\n");
        guest_destroy(&g);
        return 1;
    }
    if (hl_path_ipc[0] != '\0')
        proc_set_hl_path(hl_path_ipc);

    /* Step 6a3: Read cmdline (/proc/self/cmdline) */
    uint32_t cmdline_len_u32;
    if (ipc_read_all(ipc_fd, &cmdline_len_u32, sizeof(cmdline_len_u32)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read cmdline len\n");
        guest_destroy(&g);
        return 1;
    }
    if (cmdline_len_u32 > 0) {
        /* Always drain the cmdline bytes to keep the IPC stream in sync.
         * If the cmdline is within a reasonable size, parse and use it. */
        char *cmdline_buf = (cmdline_len_u32 <= LINUX_PATH_MAX * 4)
                          ? malloc(cmdline_len_u32) : NULL;
        if (cmdline_buf) {
            if (ipc_read_all(ipc_fd, cmdline_buf, cmdline_len_u32) < 0) {
                free(cmdline_buf);
                fprintf(stderr, "hl: fork-child: failed to read cmdline\n");
                guest_destroy(&g);
                return 1;
            }
            proc_set_cmdline_raw(cmdline_buf, cmdline_len_u32);
            free(cmdline_buf);
        } else {
            /* Drain cmdline bytes to keep the IPC stream synchronized —
             * subsequent reads expect region data next. */
            if (cmdline_len_u32 > LINUX_PATH_MAX * 4)
                fprintf(stderr, "hl: fork-child: cmdline too large (%u), skipping\n",
                        cmdline_len_u32);
            else
                fprintf(stderr, "hl: fork-child: cmdline malloc failed\n");
            char drain[256];
            uint32_t remaining = cmdline_len_u32;
            while (remaining > 0) {
                uint32_t chunk = remaining < sizeof(drain) ? remaining : sizeof(drain);
                if (ipc_read_all(ipc_fd, drain, chunk) < 0) {
                    guest_destroy(&g);
                    return 1;
                }
                remaining -= chunk;
            }
        }
    }

    /* Step 6b: Read semantic region tracking */
    uint32_t num_guest_regions;
    if (ipc_read_all(ipc_fd, &num_guest_regions, sizeof(num_guest_regions)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read region count\n");
        guest_destroy(&g);
        return 1;
    }
    if (num_guest_regions > GUEST_MAX_REGIONS)
        num_guest_regions = GUEST_MAX_REGIONS;
    if (num_guest_regions > 0) {
        if (ipc_read_all(ipc_fd, g.regions,
                         num_guest_regions * sizeof(guest_region_t)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read regions\n");
            guest_destroy(&g);
            return 1;
        }
    }
    g.nregions = (int)num_guest_regions;

    /* Step 6b2: Read VA aliases (for rosetta high-VA mappings) */
    uint32_t num_aliases;
    if (ipc_read_all(ipc_fd, &num_aliases, sizeof(num_aliases)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read alias count\n");
        guest_destroy(&g);
        return 1;
    }
    if (num_aliases > GUEST_MAX_ALIASES) {
        fprintf(stderr, "hl: fork-child: too many VA aliases: %u (max %d)\n",
                num_aliases, GUEST_MAX_ALIASES);
        guest_destroy(&g);
        return 1;
    }
    if (num_aliases > 0) {
        if (ipc_read_all(ipc_fd, g.va_aliases,
                         num_aliases * sizeof(guest_va_alias_t)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read VA aliases\n");
            guest_destroy(&g);
            return 1;
        }
    }
    g.naliases = (int)num_aliases;

    /* Step 6b3: Read preannounced regions (rosetta /proc/self/maps) */
    uint32_t num_preannounced;
    if (ipc_read_all(ipc_fd, &num_preannounced, sizeof(num_preannounced)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read preannounced count\n");
        guest_destroy(&g);
        return 1;
    }
    if (num_preannounced > GUEST_MAX_PREANNOUNCED) {
        fprintf(stderr, "hl: fork-child: too many preannounced regions: "
                "%u (max %d)\n", num_preannounced, GUEST_MAX_PREANNOUNCED);
        guest_destroy(&g);
        return 1;
    }
    if (num_preannounced > 0) {
        if (ipc_read_all(ipc_fd, g.preannounced,
                         num_preannounced * sizeof(guest_region_t)) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read preannounced\n");
            guest_destroy(&g);
            return 1;
        }
    }
    g.npreannounced = (int)num_preannounced;

    /* Step 6c: Read signal state (shifted to accommodate region tracking) */
    signal_state_t sig;
    if (ipc_read_all(ipc_fd, &sig, sizeof(sig)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read signal state\n");
        guest_destroy(&g);
        return 1;
    }
    /* POSIX: "Signals pending to the parent shall not be pending to the
     * child."  Clear pending bitmask and RT queue before applying state.
     * Note: signal_set_state() is deferred until after thread_register_main()
     * so that current_thread is non-NULL and per-thread state (blocked mask,
     * altstack) is properly restored. See signal_set_state() line 253. */
    sig.pending = 0;
    memset(sig.rt_queue, 0, sizeof(sig.rt_queue));

    /* Step 6d: Read shim blob (needed for exec in child) */
    uint32_t shim_size;
    if (ipc_read_all(ipc_fd, &shim_size, sizeof(shim_size)) < 0) {
        fprintf(stderr, "hl: fork-child: failed to read shim size\n");
        guest_destroy(&g);
        return 1;
    }
    if (shim_size > 0) {
        unsigned char *shim = malloc(shim_size);
        if (!shim) {
            fprintf(stderr, "hl: fork-child: shim alloc failed\n");
            guest_destroy(&g);
            return 1;
        }
        if (ipc_read_all(ipc_fd, shim, shim_size) < 0) {
            fprintf(stderr, "hl: fork-child: failed to read shim blob\n");
            free(shim);
            guest_destroy(&g);
            return 1;
        }
        proc_set_shim(shim, shim_size);
        /* Note: shim memory is leaked intentionally -- it must outlive the
         * process since proc_set_shim stores a pointer, not a copy. */
    }

    /* Step 7: Read sentinel */
    uint32_t sentinel;
    if (ipc_read_all(ipc_fd, &sentinel, sizeof(sentinel)) < 0 ||
        sentinel != IPC_MAGIC_SENTINEL) {
        fprintf(stderr, "hl: fork-child: bad sentinel\n");
        guest_destroy(&g);
        return 1;
    }

    inherited_snapshot = hdr.has_shm == 1;
    if (hdr.has_shm == 2)
        vfork_notify_fd = ipc_fd;
    else
        close(ipc_fd);

    /* Step 8: Create vCPU and set up registers */
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *vexit;
    HV_CHECK(hv_vcpu_create(&vcpu, &vexit, NULL));
    g.vcpu = vcpu;
    g.exit = vexit;
    g.vcpu_valid = 1;

    /* Restore system registers. For fork children, we enable the MMU
     * directly via hv_vcpu_set_sys_reg (rather than going through the
     * shim entry point) because:
     * 1. The page tables are already set up (copied from parent via IPC)
     * 2. The shim entry zeros ALL GPRs before ERET, which would destroy
     *    callee-saved registers (X19-X28, FP, LR) that the guest expects
     *    preserved across the clone() syscall
     * 3. We can restore the exact parent GPR state and only set X0=0 */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, regs.vbar_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, regs.mair_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1, regs.tcr_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, regs.ttbr0_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, regs.cpacr_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, regs.sp_el0));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, regs.sp_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, regs.tpidr_el0));

    /* Restore TTBR1 for rosetta kernel VA mappings. Without this, fork
     * children in rosetta mode can't access kbuf at kernel VA. */
    if (regs.ttbr1_el1 != 0)
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, regs.ttbr1_el1));

    /* Enable MMU directly (page tables already in guest memory from IPC).
     * SCTLR must include MMU-enable (M), caches (C, I), RES1 bits,
     * and EL0 cache maintenance access (UCI, UCT) for JIT translators. */
    uint64_t sctlr_with_mmu = SCTLR_RES1 | SCTLR_M | SCTLR_C | SCTLR_I
                             | SCTLR_DZE | SCTLR_UCT | SCTLR_UCI;
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, sctlr_with_mmu));

    /* Restore all 31 GPRs from parent state, then override X0=0 (child
     * clone return value). This preserves X1-X30 exactly as they were when
     * the parent called clone(), which is required by the Linux syscall ABI
     * (especially callee-saved X19-X28, FP=X29, LR=X30). */
    for (int i = 0; i < 31; i++)
        HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, regs.x[i]));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, 0)); /* Child gets 0 from clone */

    /* Start at the clone return point in EL0 (not the shim entry).
     * ELR_EL1 points to the guest's clone return site. SPSR_EL1 has
     * the saved EL0 state. We set PC/CPSR for EL0t execution. */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, regs.elr_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, regs.spsr_el1));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, regs.elr_el1));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0)); /* EL0t */

    proc_init();
    /* Restore identity after proc_init (which resets pid/ppid to 1/0) */
    proc_set_identity(hdr.child_pid, hdr.parent_pid);
    /* proc_set_shim was called above from IPC data (step 6d) */

    /* Register the fork child's main thread in the thread table.
     * Without this, current_thread is NULL and any syscall handler that
     * accesses per-thread state (signal masks, ptrace, CLONE_THREAD)
     * will dereference NULL. */
    thread_register_main(vcpu, vexit, hdr.child_pid, regs.sp_el1);

    /* Now that current_thread is set, apply signal state. This must happen
     * after thread_register_main() so the per-thread blocked mask and
     * altstack are properly restored to the thread entry. */
    signal_set_state(&sig);

    /* The [vvar] time page is written only by the vDSO publisher thread,
     * which does not exist in a fork child (threads are not inherited). The
     * fork child uses an independent snapshot, so it never sees the
     * parent's updates either — its clock_gettime()/gettimeofday() would be
     * frozen at the fork instant forever, and the guest takes the vDSO fast
     * path because the inherited page still carries a valid version stamp.
     * Re-establish the page and restart the publisher here. vdso_build()
     * also covers the legacy IPC copy path, which never transferred the
     * [vdso]/[vvar] pages at all. */
    if (vfork_notify_fd < 0) {
        vdso_build(&g);
        vdso_publisher_start(&g);
    }

    if (verbose)
        fprintf(stderr, "hl: fork-child: entering vCPU loop\n");

    /* Step 9: Enter vCPU run loop */
    int exit_code = vcpu_run_loop(vcpu, vexit, &g, verbose, timeout_sec, 1 /* forked main */);

    vdso_publisher_stop();
    guest_destroy(&g);
    if (vfork_notify_fd >= 0) {
        close(vfork_notify_fd);
        vfork_notify_fd = -1;
    }
    return exit_code;
}

/* ---------- sys_clone ---------- */

/* Linux clone flags */
#define LINUX_CLONE_VM             0x00000100
#define LINUX_CLONE_VFORK          0x00004000
#define LINUX_CLONE_THREAD         0x00010000
#define LINUX_CLONE_SETTLS         0x00080000
#define LINUX_CLONE_PARENT_SETTID  0x00100000
#define LINUX_CLONE_CHILD_CLEARTID 0x00200000
#define LINUX_CLONE_CHILD_SETTID   0x01000000
/* LINUX_SIGCHLD defined in syscall_signal.h (included above) */

/* ---------- CLONE_THREAD: create a new guest thread in the same VM ---------- */

/* Arguments passed to the worker pthread. Allocated by sys_clone_thread,
 * freed by the worker after vCPU creation and register setup. */
typedef struct {
    thread_entry_t *thread;
    guest_t        *guest;
    int             verbose;
    uint64_t        child_stack;
    uint64_t        flags;
    uint64_t        tls;
    /* Parent system regs to copy into the new vCPU */
    uint64_t        elr, spsr, vbar, ttbr0, ttbr1, sctlr, tcr, mair, cpacr;
    uint64_t        tpidr;
    uint64_t        gprs[31];
    uint64_t        sp_el1;
} thread_create_args_t;

/* Forward declaration — worker entry runs after sys_clone_thread */
static void *thread_create_and_run(void *arg);

static int64_t sys_clone_thread(hv_vcpu_t parent_vcpu, guest_t *g,
                                uint64_t flags, uint64_t child_stack,
                                uint64_t ptid_gva, uint64_t tls,
                                uint64_t ctid_gva, int verbose) {
    /* Allocate guest TID */
    int64_t child_tid = proc_alloc_pid();
    if (child_tid < 0) return -LINUX_EAGAIN;

    /* Allocate thread table slot */
    thread_entry_t *t = thread_alloc(child_tid,
        !g->is_rosetta && !gdb_stub_is_active());
    if (!t) {
        fprintf(stderr, "hl: clone_thread: thread table full\n");
        return -LINUX_EAGAIN;
    }

    /* Inherit parent's signal mask (POSIX: clone inherits blocked mask) */
    if (current_thread)
        t->blocked = current_thread->blocked;

    /* Allocate per-thread EL1 stack */
    uint64_t child_sp_el1 = thread_alloc_sp_el1();
    if (child_sp_el1 == 0) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }
    t->sp_el1 = child_sp_el1;

    /* Capture parent register state before spawning worker.
     * HVF binds vCPU to the creating thread, so the worker must call
     * hv_vcpu_create itself. We pass all parent state via the args. */
    uint64_t parent_elr, parent_spsr, parent_vbar, parent_ttbr0, parent_ttbr1;
    uint64_t parent_sctlr, parent_tcr, parent_mair, parent_cpacr;
    uint64_t parent_tpidr;
    parent_elr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_ELR_EL1);
    parent_spsr   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SPSR_EL1);
    parent_vbar   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_VBAR_EL1);
    parent_ttbr0  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR0_EL1);
    parent_ttbr1  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR1_EL1);
    parent_sctlr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SCTLR_EL1);
    parent_tcr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TCR_EL1);
    parent_mair   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_MAIR_EL1);
    parent_cpacr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_CPACR_EL1);
    parent_tpidr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TPIDR_EL0);

    uint64_t parent_gprs[31];
    for (int i = 0; i < 31; i++)
        parent_gprs[i] = vcpu_get_gpr(parent_vcpu, (unsigned)i);

    if (hl_trace_on(HL_TRACE_FORK)) {
        uint64_t parent_sp = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SP_EL0);
        hl_trace(HL_TRACE_FORK,
                 "clone_thread child_tid=%lld parent_sp=0x%llx child_sp=0x%llx "
                 "elr=0x%llx x18=0x%llx x21=0x%llx x24=0x%llx",
                 (long long)child_tid,
                 (unsigned long long)parent_sp,
                 (unsigned long long)child_stack,
                 (unsigned long long)parent_elr,
                 (unsigned long long)parent_gprs[18],
                 (unsigned long long)parent_gprs[21],
                 (unsigned long long)parent_gprs[24]);
    }

    thread_create_args_t *tca = calloc(1, sizeof(thread_create_args_t));
    if (!tca) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }

    tca->thread      = t;
    tca->guest       = g;
    tca->verbose     = verbose;
    tca->child_stack = child_stack;
    tca->flags       = flags;
    tca->tls         = tls;
    tca->elr         = parent_elr;
    tca->spsr        = parent_spsr;
    tca->vbar        = parent_vbar;
    tca->ttbr0       = parent_ttbr0;
    tca->ttbr1       = parent_ttbr1;
    tca->sctlr       = parent_sctlr;
    tca->tcr         = parent_tcr;
    tca->mair        = parent_mair;
    tca->cpacr       = parent_cpacr;
    tca->tpidr       = parent_tpidr;
    memcpy(tca->gprs, parent_gprs, sizeof(parent_gprs));
    tca->sp_el1      = child_sp_el1;

    /* CLONE_PARENT_SETTID: write child TID to parent's ptid address */
    if (flags & LINUX_CLONE_PARENT_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ptid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* CLONE_CHILD_CLEARTID: store the address for cleanup on exit */
    if (flags & LINUX_CLONE_CHILD_CLEARTID) {
        t->clear_child_tid = ctid_gva;
    }

    /* CLONE_CHILD_SETTID: write child TID to the child's ctid address.
     * This writes into shared guest memory (visible to child thread). */
    if (flags & LINUX_CLONE_CHILD_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ctid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* Create the host pthread (joinable — exit_group joins all workers
     * via thread_join_workers_cb before process exit). Threads clean up
     * their TID address via CLONE_CHILD_CLEARTID + futex wake.
     *
     * macOS default secondary-thread stack is only 512KB. Several syscall
     * handlers still use large on-stack buffers (e.g. 64KB I/O), and the
     * main thread's 8MB RLIMIT_STACK does not apply here — give workers
     * 2MB so they match typical Linux pthread defaults. */
    pthread_t host_thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    (void)pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);

    int err = pthread_create(&host_thread, &attr, thread_create_and_run, tca);
    pthread_attr_destroy(&attr);

    if (err != 0) {
        fprintf(stderr, "hl: clone_thread: pthread_create failed: %s\n",
                strerror(err));
        free(tca);
        thread_deactivate(t);
        return -LINUX_EAGAIN;
    }

    t->host_thread = host_thread;

    if (verbose)
        fprintf(stderr, "hl: clone_thread: child tid=%lld created\n",
                (long long)child_tid);

    return child_tid;
}

/* Worker pthread entry: creates the HVF vCPU on this thread (required by
 * Apple HVF — vCPU is bound to the creating thread), configures all
 * registers from parent state, then enters the run loop. On exit,
 * performs CLONE_CHILD_CLEARTID cleanup (write 0 + FUTEX_WAKE). */
static void *thread_create_and_run(void *arg) {
    thread_create_args_t *tca = (thread_create_args_t *)arg;
    thread_entry_t *t = tca->thread;
    guest_t *g = tca->guest;

    /* Create vCPU on THIS thread (HVF requirement) */
    if (!thread_create_vcpu(t)) {
        free(tca);
        thread_deactivate(t);
        return NULL;
    }
    hv_vcpu_t vcpu = t->vcpu;
    hv_vcpu_exit_t *vexit = t->vexit;

    /* Copy system registers from parent (shared page tables, same MMU config) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, tca->vbar));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, tca->mair));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1,  tca->tcr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, tca->ttbr0));
    if (tca->ttbr1)
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, tca->ttbr1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, tca->cpacr));

    /* MMU already on — set SCTLR with M=1 directly (page tables exist) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, tca->sctlr));

    /* Per-thread SP_EL1 (each vCPU needs its own EL1 exception stack) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, tca->sp_el1));

    /* SP_EL0 = child_stack (provided by clone caller) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, tca->child_stack));

    /* TPIDR_EL0 = thread-local storage pointer (if CLONE_SETTLS) */
    if (tca->flags & LINUX_CLONE_SETTLS) {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tls));
    } else {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tpidr));
    }

    /* ELR_EL1 = clone return point (same as parent) */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, tca->elr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, tca->spsr));

    /* Copy all 31 GPRs from parent, then set X0=0 (child clone return) */
    for (int i = 0; i < 31; i++)
        HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, tca->gprs[i]));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, 0));

    /* Start at clone return point in EL0 (not shim entry) */
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, tca->elr));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0)); /* EL0t */

    int verbose = tca->verbose;
    free(tca);

    /* Set per-thread TLS pointer and enter worker run loop */
    current_thread = t;

    if (verbose)
        fprintf(stderr, "hl: thread tid=%lld starting on vCPU\n",
                (long long)t->guest_tid);

    vcpu_run_loop(vcpu, vexit, g, verbose, 0, 0 /* worker */);

    uint64_t clear_child_tid = t->clear_child_tid;
    int64_t guest_tid = t->guest_tid;

    /* The guest join must not complete while this worker still publishes a
     * live HVF handle. An immediate exit_group would otherwise race
     * hv_vcpus_exit against hv_vcpu_destroy. */
    thread_retire_vcpu(t);

    /* CLONE_CHILD_CLEARTID: write 0 to the address and wake one waiter only
     * after the worker's vCPU handle is gone. */
    if (clear_child_tid != 0) {
        uint32_t zero = 0;
        if (guest_write(g, clear_child_tid, &zero, sizeof(zero)) == 0) {
            futex_wake_one(g, clear_child_tid);
        } else {
            fprintf(stderr, "hl: warning: thread tid=%lld clear_child_tid "
                    "write failed (gva=0x%llx)\n",
                    (long long)guest_tid,
                    (unsigned long long)clear_child_tid);
        }
    }

    if (verbose)
        fprintf(stderr, "hl: thread tid=%lld exiting\n",
                (long long)t->guest_tid);

    thread_deactivate(t);

    /* When all CLONE_THREAD workers have exited and only the main
     * thread remains, interrupt its futex_wait. Under rosetta, the
     * main thread (JIT tracer) may hang forever in an internal
     * futex_wait. CLONE_THREAD exits do not deliver SIGCHLD; this is
     * an hl/Rosetta compatibility wake. The interrupt epoch makes the
     * futex wait return EINTR without requesting exit_group, so the
     * main thread can continue and report the correct process status. */
    if (thread_active_count() == 1) {
        if (verbose)
            fprintf(stderr, "hl: last worker exited, interrupting "
                    "main thread futex_wait/poll\n");
        futex_interrupt_broadcast();
        wakeup_pipe_signal();
        thread_interrupt_all();
    }

    return NULL;
}

/* ---------- CLONE_VM: create a new thread sharing guest memory, waitable via wait4 ---------- */

/* Worker entry for vm-clone child threads. Nearly identical to
 * thread_create_and_run but sets vm-clone exit semantics. */
static void *vm_clone_thread_run(void *arg);

static int64_t sys_clone_vm(hv_vcpu_t parent_vcpu, guest_t *g,
                             uint64_t flags, uint64_t child_stack,
                             uint64_t ptid_gva, uint64_t tls,
                             uint64_t ctid_gva, int verbose) {
    /* Allocate guest TID */
    int64_t child_tid = proc_alloc_pid();
    if (child_tid < 0) return -LINUX_EAGAIN;

    /* Allocate thread table slot */
    thread_entry_t *t = thread_alloc(child_tid,
        !g->is_rosetta && !gdb_stub_is_active());
    if (!t) {
        fprintf(stderr, "hl: clone_vm: thread table full\n");
        return -LINUX_EAGAIN;
    }

    /* Mark as VM-clone child (waitable via wait4, not CLONE_THREAD) */
    t->is_vm_clone = 1;
    t->parent_tid  = current_thread ? current_thread->guest_tid : 0;
    t->exit_signal = (int)(flags & 0xFF);  /* Low byte = exit signal */
    if (t->exit_signal == 0)
        t->exit_signal = LINUX_SIGCHLD;

    /* Inherit parent's signal mask */
    if (current_thread)
        t->blocked = current_thread->blocked;

    /* Allocate per-thread EL1 stack */
    uint64_t child_sp_el1 = thread_alloc_sp_el1();
    if (child_sp_el1 == 0) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }
    t->sp_el1 = child_sp_el1;

    /* Capture parent register state */
    uint64_t parent_elr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_ELR_EL1);
    uint64_t parent_spsr   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SPSR_EL1);
    uint64_t parent_vbar   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_VBAR_EL1);
    uint64_t parent_ttbr0  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR0_EL1);
    uint64_t parent_ttbr1  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TTBR1_EL1);
    uint64_t parent_sctlr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SCTLR_EL1);
    uint64_t parent_tcr    = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TCR_EL1);
    uint64_t parent_mair   = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_MAIR_EL1);
    uint64_t parent_cpacr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_CPACR_EL1);
    uint64_t parent_tpidr  = vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_TPIDR_EL0);

    uint64_t parent_gprs[31];
    for (int i = 0; i < 31; i++)
        parent_gprs[i] = vcpu_get_gpr(parent_vcpu, (unsigned)i);

    thread_create_args_t *tca = calloc(1, sizeof(thread_create_args_t));
    if (!tca) {
        thread_deactivate(t);
        return -LINUX_ENOMEM;
    }

    tca->thread      = t;
    tca->guest       = g;
    tca->verbose     = verbose;
    tca->child_stack = child_stack ? child_stack :
                       vcpu_get_sysreg(parent_vcpu, HV_SYS_REG_SP_EL0);
    tca->flags       = flags;
    tca->tls         = tls;
    tca->elr         = parent_elr;
    tca->spsr        = parent_spsr;
    tca->vbar        = parent_vbar;
    tca->ttbr0       = parent_ttbr0;
    tca->ttbr1       = parent_ttbr1;
    tca->sctlr       = parent_sctlr;
    tca->tcr         = parent_tcr;
    tca->mair        = parent_mair;
    tca->cpacr       = parent_cpacr;
    tca->tpidr       = parent_tpidr;
    memcpy(tca->gprs, parent_gprs, sizeof(parent_gprs));
    tca->sp_el1      = child_sp_el1;

    /* CLONE_PARENT_SETTID: write child TID to parent's ptid address */
    if (flags & LINUX_CLONE_PARENT_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ptid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* CLONE_CHILD_CLEARTID: store the address for cleanup on exit */
    if (flags & LINUX_CLONE_CHILD_CLEARTID)
        t->clear_child_tid = ctid_gva;

    /* CLONE_CHILD_SETTID: write child TID to child's ctid address */
    if (flags & LINUX_CLONE_CHILD_SETTID) {
        int32_t tid32 = (int32_t)child_tid;
        if (guest_write(g, ctid_gva, &tid32, sizeof(tid32)) < 0) {
            free(tca);
            thread_deactivate(t);
            return -LINUX_EFAULT;
        }
    }

    /* Create the host pthread (2MB stack — see sys_clone_thread comment) */
    pthread_t host_thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);

    int err = pthread_create(&host_thread, &attr, vm_clone_thread_run, tca);
    pthread_attr_destroy(&attr);

    if (err != 0) {
        fprintf(stderr, "hl: clone_vm: pthread_create failed: %s\n",
                strerror(err));
        free(tca);
        thread_deactivate(t);
        return -LINUX_EAGAIN;
    }

    t->host_thread = host_thread;

    if (verbose)
        fprintf(stderr, "hl: clone_vm: child tid=%lld created "
                "(parent=%lld, flags=0x%llx)\n",
                (long long)child_tid, (long long)t->parent_tid,
                (unsigned long long)flags);

    return child_tid;
}

/* Worker entry for vm-clone children. Sets up vCPU, runs guest code,
 * then marks exit status for parent's wait4 to collect. */
static void *vm_clone_thread_run(void *arg) {
    thread_create_args_t *tca = (thread_create_args_t *)arg;
    thread_entry_t *t = tca->thread;
    guest_t *g = tca->guest;

    /* Create vCPU on THIS thread (HVF requirement) */
    if (!thread_create_vcpu(t)) {
        free(tca);
        thread_deactivate(t);
        return NULL;
    }
    hv_vcpu_t vcpu = t->vcpu;
    hv_vcpu_exit_t *vexit = t->vexit;

    /* Copy system registers from parent */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_VBAR_EL1, tca->vbar));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MAIR_EL1, tca->mair));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TCR_EL1,  tca->tcr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR0_EL1, tca->ttbr0));
    if (tca->ttbr1)
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TTBR1_EL1, tca->ttbr1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CPACR_EL1, tca->cpacr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SCTLR_EL1, tca->sctlr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL1, tca->sp_el1));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SP_EL0, tca->child_stack));

    /* TLS pointer */
    if (tca->flags & LINUX_CLONE_SETTLS) {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tls));
    } else {
        HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_TPIDR_EL0, tca->tpidr));
    }

    /* ELR_EL1 = clone return point */
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, tca->elr));
    HV_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, tca->spsr));

    /* Copy all 31 GPRs from parent, set X0=0 (child clone return) */
    for (int i = 0; i < 31; i++)
        HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0 + i, tca->gprs[i]));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, 0));

    /* Start at clone return point in EL0 */
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, tca->elr));
    HV_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0)); /* EL0t */

    int verbose = tca->verbose;
    free(tca);

    /* Set per-thread TLS pointer and enter worker run loop */
    current_thread = t;

    if (verbose)
        fprintf(stderr, "hl: vm_clone tid=%lld starting on vCPU\n",
                (long long)t->guest_tid);

    int exit_code = vcpu_run_loop(vcpu, vexit, g, verbose, 0, 0 /* worker */);

    uint64_t clear_child_tid = t->clear_child_tid;

    /* Retire the handle before exposing child exit through clear_child_tid or
     * wait4. The active slot remains reserved until the parent collects it. */
    thread_retire_vcpu(t);

    /* CLONE_CHILD_CLEARTID cleanup */
    if (clear_child_tid != 0) {
        uint32_t zero = 0;
        if (guest_write(g, clear_child_tid, &zero, sizeof(zero)) == 0)
            futex_wake_one(g, clear_child_tid);
    }

    /* Mark exit status for parent's wait4 to collect.
     * vm_exit_status uses wait-format: (exit_code << 8) for normal exit. */
    pthread_mutex_t *lock = thread_get_lock();
    pthread_mutex_lock(lock);
    t->vm_exited = 1;
    t->vm_exit_status = (exit_code & 0xFF) << 8;
    pthread_cond_broadcast(&t->ptrace_cond);
    pthread_mutex_unlock(lock);

    if (verbose)
        fprintf(stderr, "hl: vm_clone tid=%lld exiting (code=%d)\n",
                (long long)t->guest_tid, exit_code);

    /* Check if this was the last VM-clone child. In real
     * Linux, child exit delivers exit_signal (SIGCHLD) which interrupts
     * the parent's futex_wait with -EINTR. We simulate this by
     * requesting exit_group and interrupting all vCPUs. */
    int last_clone = (thread_count_active_vm_clones() == 0);

    if (last_clone) {
        if (verbose)
            fprintf(stderr, "hl: last vm_clone exited, triggering exit_group\n");
        /* The main thread may be in hv_vcpu_run or a host wait. The shared
         * exit-group helper interrupts both paths; this retired handle is no
         * longer included in the vCPU scan. */
        (void)proc_request_exit_group(exit_code);
    }

    /* Don't deactivate yet — parent needs to wait4 to collect status.
     * The slot is freed when thread_ptrace_wait reads vm_exited. */

    return NULL;
}

/* posix_spawn + IPC path for true process clone (not CLONE_THREAD/CLONE_VM).
 *
 * Kept as a separate noinline function so its locals (path buffers, register
 * snapshots) are NOT allocated on every pthread_create-backed CLONE_THREAD
 * call. Worker vCPU threads only get the macOS default ~512KB stack; the
 * pre-fix combined frame for this path was ~900KB (FD table + VFS mount
 * arrays on stack) and host-SIGBUS'd (___chkstk_darwin) when mpg123 cloned
 * a decode thread from a worker. Large arrays are heap-allocated below. */
static void release_vfork_stack(uint64_t *stack) {
    if (*stack) thread_free_sp_el1(*stack);
}

static int snapshot_backing(int source) {
    char directory[] = "/tmp/hl-fork-XXXXXX";
    if (!mkdtemp(directory)) return -1;
    int dirfd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0) {
        int saved = errno;
        rmdir(directory);
        errno = saved;
        return -1;
    }
    int fd = -1;
    if (fclonefileat(source, dirfd, "memory", 0) == 0)
        fd = openat(dirfd, "memory", O_RDWR | O_CLOEXEC);
    int saved = errno;
    unlinkat(dirfd, "memory", 0);
    close(dirfd);
    rmdir(directory);
    errno = saved;
    return fd;
}

typedef struct {
    guest_t state;
    int memory_fd;
} ipc_memory_snapshot_t;

static void release_memory_snapshot(ipc_memory_snapshot_t **snapshot) {
    ipc_memory_snapshot_t *s = *snapshot;
    if (!s) return;
    while (s->state.file_maps) {
        hl_file_map_t *m = s->state.file_maps;
        s->state.file_maps = m->next;
        close(m->fd);
        free(m->live);
        free(m);
    }
    if (s->memory_fd >= 0) close(s->memory_fd);
    free(s);
}

static ipc_memory_snapshot_t *capture_memory_snapshot(guest_t *g,
                                                      int use_shm, int shared) {
    ipc_memory_snapshot_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->memory_fd = -1;
    int rc = 0;
    /* Keep allocator metadata, primary page tables and external views at
     * one mapping epoch. IPC can block, so send only these owned copies. */
    pthread_mutex_lock(&mmap_lock);
    memcpy(&s->state, g, sizeof(*g));
    s->state.file_maps = NULL;
    hl_file_mmap_lock();
    for (hl_file_map_t *m = g->file_maps; m; m = m->next) {
        hl_file_map_t *copy = calloc(1, sizeof(*copy));
        if (!copy) { rc = -1; break; }
        copy->record = m->record;
        copy->fd = fcntl(m->fd, F_DUPFD_CLOEXEC, 0);
        copy->live = malloc(m->record.length / 4096);
        if (copy->fd < 0 || !copy->live) {
            if (copy->fd >= 0) close(copy->fd);
            free(copy->live);
            free(copy);
            rc = -1;
            break;
        }
        memcpy(copy->live, m->live, m->record.length / 4096);
        copy->next = s->state.file_maps;
        s->state.file_maps = copy;
    }
    hl_file_mmap_unlock();
    uint64_t started = hl_trace_on(HL_TRACE_FORK)
        ? clock_gettime_nsec_np(CLOCK_MONOTONIC) : 0;
    if (rc == 0 && use_shm) {
        s->memory_fd = shared ? fcntl(g->shm_fd, F_DUPFD_CLOEXEC, 0)
                              : snapshot_backing(g->shm_fd);
        if (s->memory_fd < 0) rc = -1;
    }
    int saved = errno;
    pthread_mutex_unlock(&mmap_lock);
    if (started)
        hl_trace(HL_TRACE_FORK, "backing=%s regions=%d elapsed_us=%llu",
                 shared ? "shared" : use_shm ? "snapshot" : "copy",
                 s->state.nregions,
                 (unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC) - started) / 1000));
    if (rc < 0) {
        release_memory_snapshot(&s);
        errno = saved;
        return NULL;
    }
    return s;
}

/* A partial snapshot closes IPC before the child reaches its guest
 * entry point. It has no guest PID visible to wait4, so reap it here. */
static void reap_unregistered_child(pid_t *pid) {
    if (*pid > 0) {
        while (waitpid(*pid, NULL, 0) < 0 && errno == EINTR) {}
    }
}

__attribute__((noinline))
static int64_t sys_clone_fork(hv_vcpu_t vcpu, guest_t *g, uint64_t flags,
                              uint64_t child_stack, int verbose) {
    /* We only support fork-like clone (SIGCHLD) and posix_spawn-like
     * clone (CLONE_VM|CLONE_VFORK|SIGCHLD) */
    int is_vfork = (flags & LINUX_CLONE_VFORK) != 0;
    uint64_t vfork_stack __attribute__((cleanup(release_vfork_stack))) = 0;
    if (is_vfork && (g->shm_fd < 0 || g->is_rosetta))
        return -LINUX_ENOSYS;

    int64_t child_guest_pid = proc_alloc_pid();
    if (child_guest_pid < 0) return -LINUX_EAGAIN;
    int use_shm = g->shm_fd >= 0 && !g->is_rosetta;
    ipc_memory_snapshot_t *memory_snapshot
        __attribute__((cleanup(release_memory_snapshot))) =
            capture_memory_snapshot(g, use_shm, is_vfork);
    if (!memory_snapshot) {
        hl_trace(HL_TRACE_FORK, "snapshot failed errno=%d", errno);
        return linux_errno();
    }
    const guest_t *vm = &memory_snapshot->state;

    if (verbose)
        fprintf(stderr, "hl: clone(flags=0x%llx, vfork=%d)\n",
                (unsigned long long)flags, is_vfork);

    /* Step 1: Create socketpair for IPC */
    int sock_fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sock_fds) < 0) {
        fprintf(stderr, "hl: clone: socketpair failed: %s\n", strerror(errno));
        return -LINUX_ENOMEM;
    }

    /* Step 2: Find our own executable path */
    char self_path[LINUX_PATH_MAX];
    uint32_t path_len = sizeof(self_path);
    if (_NSGetExecutablePath(self_path, &path_len) != 0) {
        fprintf(stderr, "hl: clone: _NSGetExecutablePath failed\n");
        close(sock_fds[0]);
        close(sock_fds[1]);
        return -LINUX_ENOMEM;
    }

    /* Step 3: Spawn child hl process */
    char fd_str[32];
    snprintf(fd_str, sizeof(fd_str), "%d", sock_fds[1]);

    /* Build child argv: [hl_path, [--verbose,] --fork-child, fd, NULL] */
    char *child_argv[12];
    int ci = 0;
    child_argv[ci++] = self_path;
    if (verbose) child_argv[ci++] = "--verbose";
    /* The backend is process-local state, not part of the IPC header, and
     * fork_child_main() returns before hl.c applies profile defaults — so a
     * child of `hl --audio-backend null` used to fall back to the compiled
     * default and open a real Core Audio queue. Pass it through. */
    child_argv[ci++] = "--audio-backend";
    child_argv[ci++] = (char *)hl_audio_backend_name();
    /* Inherit the parent's opt-in watchdog. Absent → child defaults to off. */
    char timeout_str[16];
    if (hl_watchdog_timeout_sec > 0) {
        snprintf(timeout_str, sizeof(timeout_str), "%d", hl_watchdog_timeout_sec);
        child_argv[ci++] = "--timeout";
        child_argv[ci++] = timeout_str;
    }
    child_argv[ci++] = "--fork-child";
    child_argv[ci++] = fd_str;
    child_argv[ci] = NULL;

    /* Set up spawn attributes — close all inherited FDs by default.
     * POSIX_SPAWN_CLOEXEC_DEFAULT (macOS extension) marks all FDs as
     * close-on-exec in the child. Without this, ALL parent host FDs
     * (pipes, sockets, etc.) leak into the child hl process, wasting
     * file descriptors and potentially preventing pipe EOF detection. */
    posix_spawnattr_t spawn_attr;
    posix_spawnattr_init(&spawn_attr);
    posix_spawnattr_setflags(&spawn_attr, POSIX_SPAWN_CLOEXEC_DEFAULT);

    /* Set up file actions — explicitly inherit only needed FDs.
     * With CLOEXEC_DEFAULT, everything is closed unless we opt in. */
    posix_spawn_file_actions_t file_actions;
    posix_spawn_file_actions_init(&file_actions);
    posix_spawn_file_actions_addinherit_np(&file_actions, STDIN_FILENO);
    posix_spawn_file_actions_addinherit_np(&file_actions, STDOUT_FILENO);
    posix_spawn_file_actions_addinherit_np(&file_actions, STDERR_FILENO);
    posix_spawn_file_actions_addinherit_np(&file_actions, sock_fds[1]);

    extern char **environ;
    pid_t child_host_pid;
    int spawn_ret = posix_spawn(&child_host_pid, self_path, &file_actions,
                                 &spawn_attr, child_argv, environ);
    posix_spawn_file_actions_destroy(&file_actions);
    posix_spawnattr_destroy(&spawn_attr);

    if (spawn_ret != 0) {
        fprintf(stderr, "hl: clone: posix_spawn failed: %s\n",
                strerror(spawn_ret));
        close(sock_fds[0]);
        close(sock_fds[1]);
        return -LINUX_ENOMEM;
    }

    /* Close child's end of socketpair in parent */
    close(sock_fds[1]);
    pid_t pending_child __attribute__((cleanup(reap_unregistered_child))) = child_host_pid;
    int ipc_sock = sock_fds[0];

    /* Step 5: Serialize state to child */

    /* Use a file snapshot when the guest has file-backed shared memory.
     * Disabled for rosetta (x86_64) mode: rosetta's JIT runtime maintains
     * process-local state (TLS, code caches, slab allocators) that can't
     * survive a snapshot — the child's rosetta would resume with the parent's
     * stale JIT state, causing corrupted translations. The legacy IPC path
     * copies only semantic memory regions, allowing rosetta to reinitialize
     * its JIT cleanly in the child. */
    if (hl_trace_on(HL_TRACE_FORK))
        hl_trace(HL_TRACE_FORK, "clone flags=0x%llx child_host=%d memory=%s",
                 (unsigned long long)flags, child_host_pid,
                 is_vfork ? "shared" : use_shm ? "snapshot" : "copy");

    /* MAP_PRIVATE of a live MAP_SHARED file is not a fork snapshot:
     * untouched pages still observe the parent's later writes. APFS gives
     * the child its own backing without remapping the parent's HVF memory,
     * and that backing can also support nested fork/vfork. */

    /* Header */
    ipc_header_t hdr = {
        .magic = IPC_MAGIC_HEADER,
        .version = IPC_VERSION,
        .ipa_bits = vm->ipa_bits,
        .has_shm = is_vfork ? 2 : (uint32_t)use_shm,
        .child_pid = child_guest_pid,
        .parent_pid = proc_get_pid(),
        .guest_size = vm->guest_size,
        .brk_base = vm->brk_base,
        .brk_current = vm->brk_current,
        .stack_base = vm->stack_base,
        .stack_top = vm->stack_top,
        .mmap_next = vm->mmap_next,
        .mmap_end = vm->mmap_end,
        .pt_pool_next = vm->pt_pool_next,
        .ttbr0 = vm->ttbr0,
        /* Rosetta state */
        .is_rosetta = (uint32_t)vm->is_rosetta,
        .ttbr1 = vm->ttbr1,
        .kbuf_gpa = vm->kbuf_gpa,
        .mmap_rx_next = vm->mmap_rx_next,
        .mmap_rx_end = vm->mmap_rx_end,
        .rosetta_guest_base = vm->rosetta_guest_base,
        .rosetta_va_base    = vm->rosetta_va_base,
        .rosetta_size       = vm->rosetta_size,
    };
    if (ipc_write_all(ipc_sock, &hdr, sizeof(hdr)) < 0) {
        fprintf(stderr, "hl: clone: failed to send header\n");
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    int allocator_fd = proc_pid_allocator_export();
    int allocator_sent = allocator_fd >= 0
        ? send_fds(ipc_sock, &allocator_fd, 1) : -1;
    if (allocator_fd >= 0) close(allocator_fd);
    if (allocator_sent < 0) {
        fprintf(stderr, "hl: clone: failed to send PID allocator\n");
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* COW path: send shm fd to child via SCM_RIGHTS */
    if (use_shm) {
        int memory_fd = memory_snapshot->memory_fd;
        if (send_fds(ipc_sock, &memory_fd, 1) < 0) {
            fprintf(stderr, "hl: clone: failed to send shm fd\n");
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Registers -- capture current vCPU state */
    ipc_registers_t regs = {0};
    regs.elr_el1   = vcpu_get_sysreg(vcpu, HV_SYS_REG_ELR_EL1);
    regs.sp_el0    = child_stack ? child_stack :
                    vcpu_get_sysreg(vcpu, HV_SYS_REG_SP_EL0);
    regs.spsr_el1  = vcpu_get_sysreg(vcpu, HV_SYS_REG_SPSR_EL1);
    regs.vbar_el1  = vcpu_get_sysreg(vcpu, HV_SYS_REG_VBAR_EL1);
    regs.ttbr0_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_TTBR0_EL1);
    regs.sctlr_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_SCTLR_EL1);
    regs.tcr_el1   = vcpu_get_sysreg(vcpu, HV_SYS_REG_TCR_EL1);
    regs.mair_el1  = vcpu_get_sysreg(vcpu, HV_SYS_REG_MAIR_EL1);
    regs.cpacr_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_CPACR_EL1);
    regs.tpidr_el0 = vcpu_get_sysreg(vcpu, HV_SYS_REG_TPIDR_EL0);
    regs.sp_el1    = vcpu_get_sysreg(vcpu, HV_SYS_REG_SP_EL1);
    if (is_vfork) {
        regs.sp_el1 = thread_alloc_sp_el1();
        vfork_stack = regs.sp_el1;
        if (!regs.sp_el1) {
            close(ipc_sock);
            return -LINUX_EAGAIN;
        }
    }
    regs.ttbr1_el1 = vcpu_get_sysreg(vcpu, HV_SYS_REG_TTBR1_EL1);
    for (int i = 0; i < 31; i++)
        regs.x[i] = vcpu_get_gpr(vcpu, (unsigned)i);

    if (ipc_write_all(ipc_sock, &regs, sizeof(regs)) < 0) {
        fprintf(stderr, "hl: clone: failed to send registers\n");
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Memory regions — skipped entirely in COW path (child has full snapshot) */
    if (use_shm) {
        /* Send 0 regions — child already has all memory via COW */
        uint32_t zero_regions = 0;
        if (ipc_write_all(ipc_sock, &zero_regions, sizeof(zero_regions)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    } else {
        /* Legacy path: enumerate from the captured allocator state.
         * The data still uses the legacy copy path, not an APFS snapshot. */
        #define MAX_USED_REGIONS 16
        used_region_t used[MAX_USED_REGIONS];
        unsigned int shim_sz = proc_get_shim_size();
        int nregions = guest_get_used_regions(vm, shim_sz, used, MAX_USED_REGIONS);
        uint32_t num_regions = (uint32_t)nregions;
        if (ipc_write_all(ipc_sock, &num_regions, sizeof(num_regions)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }

        for (int i = 0; i < nregions; i++) {
            ipc_region_header_t rhdr = {
                .offset = used[i].offset,
                .size = used[i].size,
            };
            if (hl_trace_on(HL_TRACE_FORK))
                hl_trace(HL_TRACE_FORK,
                         "send region=%d offset=0x%llx bytes=%llu",
                         i, (unsigned long long)rhdr.offset,
                         (unsigned long long)rhdr.size);
            if (ipc_write_all(ipc_sock, &rhdr, sizeof(rhdr)) < 0) {
                close(ipc_sock);
                return -LINUX_ENOMEM;
            }

            /* Send region data in 1MB chunks */
            uint8_t *src = (uint8_t *)g->host_base + used[i].offset;
            size_t remaining = used[i].size;
            while (remaining > 0) {
                size_t chunk = remaining > ((size_t)1024 * 1024) ? ((size_t)1024 * 1024) : remaining;
                if (ipc_write_all(ipc_sock, src, chunk) < 0) {
                    close(ipc_sock);
                    return -LINUX_ENOMEM;
                }
                src += chunk;
                remaining -= chunk;
                if (hl_trace_on(HL_TRACE_FORK) &&
                    ((rhdr.size - remaining) % (64 * 1024 * 1024) == 0 ||
                     remaining == 0))
                    hl_trace(HL_TRACE_FORK, "sent region=%d bytes=%llu/%llu",
                             i, (unsigned long long)(rhdr.size - remaining),
                             (unsigned long long)rhdr.size);
            }
        }
    }

    /* FD table -- count open fds and send entries + host fds via SCM_RIGHTS.
     * Note: CLOEXEC FDs are inherited across fork (POSIX semantics).
     * CLOEXEC only takes effect at exec (handled in syscall_exec.c).
     *
     * Heap-allocate the FD_TABLE_SIZE snapshots: on-stack they alone are
     * hundreds of KB and would blow the 512KB default pthread stack if this
     * path were ever reached from a worker vCPU thread. */
    ipc_fd_entry_t *fd_entries = calloc(FD_TABLE_SIZE, sizeof(*fd_entries));
    int *host_fds_to_send = calloc((1 + HL_NETLINK_AUX_FDS) * FD_TABLE_SIZE,
                                  sizeof(*host_fds_to_send));
    /* Track which host_fds were duped (need close) vs passed as-is (STDIO) */
    int *host_fds_duped = calloc((1 + HL_NETLINK_AUX_FDS) * FD_TABLE_SIZE,
                                sizeof(*host_fds_duped));
    hl_fork_object_record_t *obj_records =
        calloc(FD_TABLE_SIZE, sizeof(*obj_records));
    int32_t *obj_gfds = calloc(FD_TABLE_SIZE, sizeof(*obj_gfds));
    /* Snapshot of the table taken under fd_lock. Everything that can block
     * (the OSS export, which takes the audio stream mutex, and open()/dup())
     * runs afterwards with the lock released. */
    struct fd_scan {
        int gfd;
        int type;
        int linux_flags;
        int host_fd;
        int dev_index;        /* FD_DEVICE registry index, else -1 */
        hl_open_file_t *of;   /* retained when set; released after use */
        void *vdir;
    } *scan = calloc(FD_TABLE_SIZE, sizeof(*scan));
    if (!fd_entries || !host_fds_to_send || !host_fds_duped ||
        !obj_records || !obj_gfds || !scan) {
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        free(scan);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    uint32_t num_fds = 0;
    uint32_t num_objects = 0;
    uint32_t num_seq_states = 0;

    /* Pass 1: snapshot the FD table under fd_lock. Nothing here blocks.
     *
     * The OSS export must NOT run here: it takes the audio stream mutex,
     * which CLAUDE.md documents as a leaf lock to be taken only after
     * releasing fd_lock. A writer parked in hl_audio_stream_write() holds
     * that mutex across a wait that only the Core Audio callback ends, so
     * exporting under fd_lock could block every FD syscall on every vCPU
     * thread indefinitely. Retain the open-file so it stays alive once the
     * lock is dropped. */
    int nscan = 0;
    pthread_mutex_lock(&fd_lock);
    for (int i = 0; i < FD_TABLE_SIZE; i++) {
        if (fd_table[i].type == FD_CLOSED) continue;
        scan[nscan].gfd         = i;
        scan[nscan].type        = fd_table[i].type;
        scan[nscan].linux_flags = fd_table[i].linux_flags;
        scan[nscan].host_fd     = fd_table[i].host_fd;
        scan[nscan].dev_index   = (fd_table[i].type == FD_DEVICE)
                                ? hl_device_node_index(fd_table[i].dir) : -1;
        scan[nscan].of          = NULL;
        if (fd_table[i].type == FD_VIRTUAL_DIR) {
            scan[nscan].vdir = fd_table[i].dir;
            hl_vdir_retain(scan[nscan].vdir);
        }
        if (fd_table[i].of && (hl_oss_fd_needs_recreate(fd_table[i].type) ||
                              fd_table[i].type == FD_SEQPACKET ||
                              fd_table[i].type == FD_NETLINK ||
                              fd_table[i].of->mmap_fd >= 0)) {
            scan[nscan].of = fd_table[i].of;
            hl_open_file_retain(scan[nscan].of);
        }
        nscan++;
    }
    pthread_mutex_unlock(&fd_lock);

    /* Pass 2: blocking work with fd_lock released. */
    for (int s = 0; s < nscan; s++) {
        int i = scan[s].gfd;
        int host_fd;
        int was_duped = 0;
        int has_object = 0;
        int recreate_epoll = 0;
        int mmap_backing = 0;

        if (scan[s].of && scan[s].type == FD_REGULAR) {
            int backing = fcntl(scan[s].of->mmap_fd, F_DUPFD_CLOEXEC, 0);
            host_fd = dup(scan[s].host_fd);
            hl_open_file_release(scan[s].of);
            if (backing < 0 || host_fd < 0) {
                if (backing >= 0) close(backing);
                if (host_fd >= 0) close(host_fd);
                continue;
            }
            host_fds_to_send[FD_TABLE_SIZE + num_seq_states] = backing;
            host_fds_duped[FD_TABLE_SIZE + num_seq_states++] = 1;
            was_duped = 1;
            mmap_backing = IPC_FD_MMAP_BACKING;
        } else if (scan[s].type == FD_NETLINK) {
            int auxiliary[HL_NETLINK_AUX_FDS];
            int exported = scan[s].of ? hl_netlink_export(scan[s].of, auxiliary) : -1;
            host_fd = dup(scan[s].host_fd);
            hl_open_file_release(scan[s].of);
            if (exported < 0 || host_fd < 0) {
                if (host_fd >= 0) close(host_fd);
                if (!exported) for (int j = 0; j < HL_NETLINK_AUX_FDS; j++)
                    hl_netlink_close_aux(auxiliary[j]);
                continue;
            }
            for (int j = 0; j < HL_NETLINK_AUX_FDS; j++) {
                host_fds_to_send[FD_TABLE_SIZE + num_seq_states] = auxiliary[j];
                host_fds_duped[FD_TABLE_SIZE + num_seq_states++] = 1;
            }
            was_duped = 1;
        } else if (scan[s].of && scan[s].type != FD_SEQPACKET) {
            /* OSS / synthetic: export open-file config; do NOT share stream FDs.
             * Take the placeholder fd first — committing num_objects before it
             * could leave an object record with no matching FD entry. */
            hl_fork_object_record_t rec;
            if (hl_oss_fork_export(scan[s].of, &rec) != 0) {
                hl_open_file_release(scan[s].of);
                continue;
            }
            host_fd = open("/dev/null", O_RDWR);
            if (host_fd < 0) {
                hl_open_file_release(scan[s].of);
                continue;
            }
            has_object = 1;
            obj_gfds[num_objects] = i;
            obj_records[num_objects] = rec;
            num_objects++;
            was_duped = 1;
            hl_open_file_release(scan[s].of);
        } else if (scan[s].type == FD_SEQPACKET) {
            int state_fd = scan[s].of
                ? dup(((hl_seqpacket_state_t *)scan[s].of->state)->fd) : -1;
            host_fd = dup(scan[s].host_fd);
            hl_open_file_release(scan[s].of);
            if (state_fd < 0 || host_fd < 0) {
                if (state_fd >= 0) close(state_fd);
                if (host_fd >= 0) close(host_fd);
                continue;
            }
            host_fds_to_send[FD_TABLE_SIZE + num_seq_states] = state_fd;
            host_fds_duped[FD_TABLE_SIZE + num_seq_states++] = 1;
            was_duped = 1;
        } else if (scan[s].type == FD_VIRTUAL_DIR) {
            host_fd = hl_vdir_export(scan[s].vdir);
            hl_vdir_release(scan[s].vdir);
            if (host_fd < 0) continue;
            was_duped = 1;
        } else if (scan[s].type == FD_EPOLL) {
            /* kqueue fds cannot be sent with SCM_RIGHTS on Darwin.  Preserve
             * the 1:1 descriptor framing with a transferable placeholder;
             * IPC v7 sends the semantic epoll state after the object graph. */
            host_fd = open("/dev/null", O_RDWR);
            if (host_fd < 0) continue;
            recreate_epoll = 1;
            was_duped = 1;
        } else if (scan[s].type != FD_STDIO) {
            /* Dup the fd so child gets its own copy */
            if (scan[s].host_fd < 0) continue;
            int duped = dup(scan[s].host_fd);
            if (duped < 0) continue; /* Skip entry if dup fails */
            host_fd = duped;
            was_duped = 1;
        } else {
            /* For stdio, send the actual fd (0, 1, 2) */
            host_fd = scan[s].host_fd;
        }

        fd_entries[num_fds].guest_fd = i;
        fd_entries[num_fds].type = scan[s].type;
        fd_entries[num_fds].linux_flags = scan[s].linux_flags;
        /* FD_DEVICE never has an open-file object, so `pad` is free to carry
         * the registry-node index — the child re-derives its .dir from it so
         * fstat on an inherited /dev fd keeps the Linux device numbers (V6).
         * -1 stays -1 (no node). */
        if (scan[s].type == FD_DEVICE)
            fd_entries[num_fds].pad = scan[s].dev_index;
        else if (recreate_epoll)
            fd_entries[num_fds].pad = IPC_FD_RECREATE_EPOLL;
        else
            fd_entries[num_fds].pad = has_object ? IPC_FD_HAS_OBJECT : mmap_backing;
        host_fds_to_send[num_fds] = host_fd;
        host_fds_duped[num_fds] = was_duped;
        num_fds++;
    }
    free(scan);
    scan = NULL;
    memmove(host_fds_to_send + num_fds, host_fds_to_send + FD_TABLE_SIZE,
            num_seq_states * sizeof(*host_fds_to_send));
    memmove(host_fds_duped + num_fds, host_fds_duped + FD_TABLE_SIZE,
            num_seq_states * sizeof(*host_fds_duped));
    int num_host_fds = (int)(num_fds + num_seq_states);

    if (ipc_write_all(ipc_sock, &num_fds, sizeof(num_fds)) < 0) {
        for (int fi = 0; fi < num_host_fds; fi++)
            if (host_fds_duped[fi]) hl_netlink_close_aux(host_fds_to_send[fi]);
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    if (num_fds > 0) {
        if (ipc_write_all(ipc_sock, fd_entries, num_fds * sizeof(ipc_fd_entry_t)) < 0) {
            for (int fi = 0; fi < num_host_fds; fi++)
                if (host_fds_duped[fi]) hl_netlink_close_aux(host_fds_to_send[fi]);
            free(fd_entries);
            free(host_fds_to_send);
            free(host_fds_duped);
            free(obj_records);
            free(obj_gfds);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }

        /* Send host FDs via SCM_RIGHTS */
        if (send_fds(ipc_sock, host_fds_to_send, num_host_fds) < 0) {
            fprintf(stderr, "hl: clone: failed to send fds via SCM_RIGHTS\n");
            for (int fi = 0; fi < num_host_fds; fi++) {
                if (host_fds_duped[fi])
                    hl_netlink_close_aux(host_fds_to_send[fi]);
            }
            free(fd_entries);
            free(host_fds_to_send);
            free(host_fds_duped);
            free(obj_records);
            free(obj_gfds);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }

        /* Close duped fds in parent.  The host_fds_duped[] array
         * tracks which entries were dup()'d (1:1 with fd_entries). */
        for (int fi = 0; fi < num_host_fds; fi++) {
            if (host_fds_duped[fi])
                hl_netlink_close_aux(host_fds_to_send[fi]);
        }
    }

    /* IPC v5 object graph after SCM_RIGHTS (even if num_fds==0 send count). */
    if (ipc_write_all(ipc_sock, &num_objects, sizeof(num_objects)) < 0) {
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    for (uint32_t oi = 0; oi < num_objects; oi++) {
        if (ipc_write_all(ipc_sock, &obj_gfds[oi], sizeof(obj_gfds[oi])) < 0 ||
            ipc_write_all(ipc_sock, &obj_records[oi], sizeof(obj_records[oi])) < 0) {
            free(fd_entries);
            free(host_fds_to_send);
            free(host_fds_duped);
            free(obj_records);
            free(obj_gfds);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        if (hl_trace_on(HL_TRACE_FORK))
            hl_trace(HL_TRACE_FORK, "export gfd=%d kind=%u policy=recreate-empty",
                     (int)obj_gfds[oi], obj_records[oi].kind);
    }

    if (send_epoll_states(ipc_sock, fd_entries, num_fds) < 0) {
        fprintf(stderr, "hl: clone: failed to send epoll state\n");
        free(fd_entries);
        free(host_fds_to_send);
        free(host_fds_duped);
        free(obj_records);
        free(obj_gfds);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    free(fd_entries);
    free(host_fds_to_send);
    free(host_fds_duped);
    free(obj_records);
    free(obj_gfds);
    fd_entries = NULL;
    host_fds_to_send = NULL;
    host_fds_duped = NULL;
    obj_records = NULL;
    obj_gfds = NULL;

    /* Process info: cwd + umask (+ VFS config for rooted mode) */
    char cwd[LINUX_PATH_MAX] = {0};
    if (hl_vfs_mode() == HL_FS_ROOTED) {
        const char *gcwd = hl_vfs_cwd();
        if (gcwd) snprintf(cwd, sizeof(cwd), "%s", gcwd);
    } else {
        getcwd(cwd, sizeof(cwd));
    }
    mode_t cur_umask = umask(0);
    umask(cur_umask);
    uint32_t umask_val = (uint32_t)cur_umask;

    if (ipc_write_all(ipc_sock, cwd, sizeof(cwd)) < 0 ||
        ipc_write_all(ipc_sock, &umask_val, sizeof(umask_val)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* VFS config reconstruction (mounts + mode + cwd). Heap-allocate:
     * hl_vfs_t is ~0.5MB (64 mounts × path pairs) — too big for worker stacks. */
    {
        hl_vfs_t *vfs_snap = calloc(1, sizeof(*vfs_snap));
        if (!vfs_snap) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        hl_vfs_fork_export(vfs_snap);
        int werr = ipc_write_all(ipc_sock, vfs_snap, sizeof(*vfs_snap));
        free(vfs_snap);
        if (werr < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Attached SysV SHM segments. They must stay SHARED across fork, but the
     * Stage-2 override lives in the parent's VM only and the segment table is
     * process-local, so without this the child silently resolved SHM guest
     * VAs to its own COW copy of primary RAM. */
    {
        int shm_max = hl_shm_fork_max();
        hl_shm_fork_rec_t *shm_recs =
            calloc((size_t)shm_max, sizeof(*shm_recs));
        if (!shm_recs) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        int32_t nshm = (int32_t)hl_shm_fork_export(shm_recs, shm_max);
        if (ipc_write_all(ipc_sock, &nshm, sizeof(nshm)) < 0 ||
            (nshm > 0 && ipc_write_all(ipc_sock, shm_recs,
                                       (size_t)nshm * sizeof(*shm_recs)) < 0)) {
            free(shm_recs);
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
        free(shm_recs);
    }

    /* External Stage-2 views are not part of the primary RAM snapshot. */
    if (send_file_maps(ipc_sock, vm->file_maps) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Sysroot path (for dynamic linker library resolution) */
    char sysroot_ipc[LINUX_PATH_MAX] = {0};
    const char *sr = proc_get_sysroot();
    if (sr) strncpy(sysroot_ipc, sr, sizeof(sysroot_ipc) - 1);
    if (ipc_write_all(ipc_sock, sysroot_ipc, sizeof(sysroot_ipc)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* ELF path (for /proc/self/exe) and hl path (for rosettad spawn) */
    char elf_path_ipc[LINUX_PATH_MAX] = {0};
    const char *ep = proc_get_elf_path();
    if (ep) strncpy(elf_path_ipc, ep, sizeof(elf_path_ipc) - 1);
    char hl_path_ipc[LINUX_PATH_MAX] = {0};
    const char *hp = proc_get_hl_path();
    if (hp) strncpy(hl_path_ipc, hp, sizeof(hl_path_ipc) - 1);
    if (ipc_write_all(ipc_sock, elf_path_ipc, sizeof(elf_path_ipc)) < 0 ||
        ipc_write_all(ipc_sock, hl_path_ipc, sizeof(hl_path_ipc)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Cmdline (for /proc/self/cmdline) */
    size_t cmdline_len = 0;
    const char *cmdline = proc_get_cmdline(&cmdline_len);
    uint32_t cmdline_len_u32 = (uint32_t)cmdline_len;
    if (ipc_write_all(ipc_sock, &cmdline_len_u32, sizeof(cmdline_len_u32)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (cmdline_len_u32 > 0 && cmdline) {
        if (ipc_write_all(ipc_sock, cmdline, cmdline_len_u32) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Semantic region tracking */
    uint32_t num_guest_regions = (uint32_t)vm->nregions;
    if (ipc_write_all(ipc_sock, &num_guest_regions, sizeof(num_guest_regions)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (num_guest_regions > 0) {
        if (ipc_write_all(ipc_sock, vm->regions,
                          num_guest_regions * sizeof(guest_region_t)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* VA aliases (for rosetta high-VA mappings).
     * Without these, fork children in rosetta mode can't resolve
     * high virtual addresses via guest_ptr/read/write. */
    uint32_t num_aliases = (uint32_t)vm->naliases;
    if (ipc_write_all(ipc_sock, &num_aliases, sizeof(num_aliases)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (num_aliases > 0) {
        if (ipc_write_all(ipc_sock, vm->va_aliases,
                          num_aliases * sizeof(guest_va_alias_t)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Preannounced regions (rosetta /proc/self/maps entries) */
    uint32_t num_preannounced = (uint32_t)vm->npreannounced;
    if (ipc_write_all(ipc_sock, &num_preannounced, sizeof(num_preannounced)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (num_preannounced > 0) {
        if (ipc_write_all(ipc_sock, vm->preannounced,
                          num_preannounced * sizeof(guest_region_t)) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Signal state */
    const signal_state_t *sig = signal_get_state();
    if (ipc_write_all(ipc_sock, sig, sizeof(signal_state_t)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* Shim blob (needed for child exec) */
    const unsigned char *shim_ptr = proc_get_shim_blob();
    uint32_t shim_size_u32 = proc_get_shim_size();
    if (ipc_write_all(ipc_sock, &shim_size_u32, sizeof(shim_size_u32)) < 0) {
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }
    if (shim_size_u32 > 0 && shim_ptr) {
        if (ipc_write_all(ipc_sock, shim_ptr, shim_size_u32) < 0) {
            close(ipc_sock);
            return -LINUX_ENOMEM;
        }
    }

    /* Do not let a child start running if we cannot retain its status. */
    int slot = proc_reserve_child();
    if (slot < 0) {
        close(ipc_sock);
        return -LINUX_EAGAIN;
    }
    uint32_t sentinel = IPC_MAGIC_SENTINEL;
    if (ipc_write_all(ipc_sock, &sentinel, sizeof(sentinel)) < 0) {
        proc_publish_child(slot, 0, 0);
        close(ipc_sock);
        return -LINUX_ENOMEM;
    }

    /* After COW fork: parent stays on MAP_SHARED (no remap was done).
     * The shm fd is kept open so subsequent forks can also use COW.
     * The child has its own snapshot, or shares backing only for vfork. */

    /* Step 6: Record child in process table */
    proc_publish_child(slot, child_host_pid, child_guest_pid);
    pending_child = 0;

    /* The child holds IPC open only while it shares our address space.
     * Exec detaches RAM before closing it; exit closes it during teardown. */
    if (is_vfork) {
        char byte;
        while (read(ipc_sock, &byte, 1) < 0 && errno == EINTR) {}
    }
    close(ipc_sock);

    if (verbose)
        fprintf(stderr, "hl: clone: child pid=%lld (host=%d)\n",
                (long long)child_guest_pid, child_host_pid);

    return child_guest_pid;
}

int64_t sys_clone(hv_vcpu_t vcpu, guest_t *g, uint64_t flags,
                  uint64_t child_stack, uint64_t ptid_gva,
                  uint64_t tls, uint64_t ctid_gva, int verbose) {
    /* There is no Linux namespace implementation behind these flags.
     * Accepting them creates an ordinary child while claiming isolation. */
    if (flags & UINT64_C(0x7e020000))
        return -LINUX_EPERM;

    /* CLONE_THREAD: create a new thread in the same VM (not a new process).
     * Must stay a thin dispatcher — see sys_clone_fork comment about stack. */
    if (flags & LINUX_CLONE_THREAD) {
        return sys_clone_thread(vcpu, g, flags, child_stack,
                                ptid_gva, tls, ctid_gva, verbose);
    }

    /* CLONE_VM without CLONE_THREAD: create an in-process VM-clone child.
     * Used by Rosetta's two-process JIT: the inferior shares guest memory
     * but has a separate TID and is waitable via wait4/ptrace. */
    if ((flags & LINUX_CLONE_VM) && !(flags & LINUX_CLONE_VFORK)) {
        return sys_clone_vm(vcpu, g, flags, child_stack,
                            ptid_gva, tls, ctid_gva, verbose);
    }

    return sys_clone_fork(vcpu, g, flags, child_stack, verbose);
}
