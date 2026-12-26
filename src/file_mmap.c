/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
#include "file_mmap.h"
#include "syscall.h"
#include "syscall_internal.h"
#include "trace.h"
#include "fd_object.h"
#include "video.h"
#include <Hypervisor/Hypervisor.h>
#include <mach/vm_page_size.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdio.h>
#include <errno.h>

static pthread_mutex_t file_map_lock = PTHREAD_MUTEX_INITIALIZER;

void hl_file_mmap_lock(void) { pthread_mutex_lock(&file_map_lock); }
void hl_file_mmap_unlock(void) { pthread_mutex_unlock(&file_map_lock); }

static uint64_t host_align(uint64_t size) {
    return (size + vm_page_size - 1) & ~((uint64_t)vm_page_size - 1);
}

/* Keep live views in IPA order, including views restored by fork. A
 * first-fit search then visits each view at most once, even for a large
 * batch of equal-sized compositor tiles. */
static uint64_t find_ipa(const guest_t *g, uint64_t ipa, uint64_t size) {
    for (const hl_file_map_t *m = g->file_maps; m; m = m->next) {
        if (m->record.ipa + m->record.map_size <= ipa) continue;
        if (ipa + size <= m->record.ipa) return ipa;
        ipa = m->record.ipa + m->record.map_size;
    }
    return size <= g->mmap_limit + HL_FILE_MAP_BYTES - ipa ? ipa : 0;
}

static void insert_map(guest_t *g, hl_file_map_t *m) {
    hl_file_map_t **link = &g->file_maps;
    while (*link && (*link)->record.ipa < m->record.ipa)
        link = &(*link)->next;
    m->next = *link;
    *link = m;
}

static void release_map(guest_t *g, hl_file_map_t *m) {
    (void)hv_vm_unmap(m->record.ipa, m->record.map_size);
    hv_return_t rc = hv_vm_map((char *)g->host_base + m->record.ipa,
                               m->record.ipa, m->record.map_size,
                               HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (rc != HV_SUCCESS)
        hl_trace(HL_TRACE_PROC, "shared mmap restore failed hv=%d", rc);
    munmap(m->host, m->record.map_size);
    close(m->fd);
    free(m->live);
    free(m);
}

void hl_file_mmap_clear(guest_t *g) {
    hl_file_mmap_lock();
    while (g->file_maps) {
        hl_file_map_t *m = g->file_maps;
        g->file_maps = m->next;
        release_map(g, m);
    }
    hl_file_mmap_unlock();
}

static int map_host(guest_t *g, hl_file_map_t *m) {
    uint64_t mask = (uint64_t)vm_page_size - 1;
    m->host = mmap(NULL, m->record.map_size,
                   PROT_READ | (m->record.writable ? PROT_WRITE : 0),
                   MAP_SHARED, m->fd, (off_t)(m->record.offset & ~mask));
    if (m->host == MAP_FAILED) return -1;
    if (hv_vm_unmap(m->record.ipa, m->record.map_size) != HV_SUCCESS) {
        munmap(m->host, m->record.map_size);
        return -1;
    }
    hv_return_t rc = hv_vm_map(m->host, m->record.ipa, m->record.map_size,
                               HV_MEMORY_READ |
                               (m->record.writable ? HV_MEMORY_WRITE : 0));
    if (rc != HV_SUCCESS) {
        hl_trace(HL_TRACE_PROC, "shared mmap host map failed hv=%d writable=%d",
                 rc, m->record.writable);
        (void)hv_vm_map((char *)g->host_base + m->record.ipa, m->record.ipa,
                        m->record.map_size,
                        HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
        munmap(m->host, m->record.map_size);
        return -1;
    }
    return 0;
}

static hl_file_map_t *create_map(guest_t *g, const hl_file_map_record_t *r,
                                 int fd, const unsigned char *live) {
    uint64_t band_end = g->mmap_limit + HL_FILE_MAP_BYTES;
    if (!r->length || ((r->va | r->length | r->offset) & 4095) ||
        r->va >= g->mmap_limit || r->length > g->mmap_limit - r->va ||
        r->offset > INT64_MAX || r->length > INT64_MAX - r->offset ||
        r->ipa < g->mmap_limit || r->ipa >= band_end ||
        r->map_size > band_end - r->ipa ||
        (r->ipa & (vm_page_size - 1)) ||
        r->map_size != host_align(r->length + r->offset % vm_page_size) ||
        /* Fork must restore the exact IPA without displacing another view. */
        (live && find_ipa(g, r->ipa, r->map_size) != r->ipa)) {
        close(fd);
        return NULL;
    }
    hl_file_map_t *m = calloc(1, sizeof(*m));
    if (!m) { close(fd); return NULL; }
    m->record = *r;
    m->fd = fd;
    m->live = malloc(r->length / 4096);
    if (!m->live || map_host(g, m) < 0) {
        close(fd);
        free(m->live);
        free(m);
        return NULL;
    }
    if (live) memcpy(m->live, live, r->length / 4096);
    else memset(m->live, 1, r->length / 4096);
    return m;
}

static int munmap_locked(guest_t *g, uint64_t start, uint64_t end) {
    /* Preallocate every needed L3 table before changing any live view. */
    for (hl_file_map_t *m = g->file_maps; m; m = m->next) {
        uint64_t lo = start > m->record.va ? start : m->record.va;
        uint64_t hi = end < m->record.va + m->record.length ?
                      end : m->record.va + m->record.length;
        for (uint64_t va = lo; va < hi; va = (va + BLOCK_2MB) & ~(BLOCK_2MB - 1))
            if (guest_split_block(g, va) < 0) return -LINUX_ENOMEM;
    }
    hl_file_map_t **link = &g->file_maps;
    while (*link) {
        hl_file_map_t *m = *link;
        uint64_t lo = start > m->record.va ? start : m->record.va;
        uint64_t hi = end < m->record.va + m->record.length ?
                      end : m->record.va + m->record.length;
        if (lo >= hi) {
            link = &m->next;
            continue;
        }
        for (uint64_t va = lo; va < hi; va += 4096) {
            size_t page = (va - m->record.va) / 4096;
            if (!m->live[page]) continue;
            if (guest_remap_pages(g, va, va + 4096, va, 0) < 0)
                return -LINUX_ENOMEM;
            m->live[page] = 0;
        }
        int any = 0;
        for (uint64_t i = 0; i < m->record.length / 4096; i++)
            any |= m->live[i];
        if (!any) {
            *link = m->next;
            release_map(g, m);
        } else {
            link = &m->next;
        }
    }
    return 0;
}

int hl_file_mprotect(guest_t *g, uint64_t start, uint64_t end, int prot) {
    int rc = 0;
    hl_file_mmap_lock();
    for (hl_file_map_t *m = g->file_maps; m; m = m->next) {
        if (!(prot & LINUX_PROT_EXEC) &&
            (!(prot & LINUX_PROT_WRITE) || m->record.writable)) continue;
        uint64_t lo = start > m->record.va ? start : m->record.va;
        uint64_t hi = end < m->record.va + m->record.length ?
                      end : m->record.va + m->record.length;
        for (uint64_t va = lo; va < hi; va += 4096) {
            if (!m->live[(va - m->record.va) / 4096]) continue;
            rc = prot & LINUX_PROT_EXEC ? -LINUX_EOPNOTSUPP : -LINUX_EACCES;
            goto done;
        }
    }
done:
    hl_file_mmap_unlock();
    return rc;
}

void *hl_file_mmap_resolve(const guest_t *g, uint64_t va, uint64_t *avail) {
    void *result = NULL;
    hl_file_mmap_lock();
    uint64_t contiguous = UINT64_MAX;
    for (const hl_file_map_t *m = g->file_maps; m; m = m->next) {
        uint64_t end = m->record.va + m->record.length;
        if (va >= end) continue;
        uint64_t page = va > m->record.va ? (va - m->record.va) / 4096 : 0;
        uint64_t pages = m->record.length / 4096;
        if (va >= m->record.va && m->live[page]) {
            uint64_t next = page + 1;
            while (next < pages && m->live[next]) next++;
            contiguous = m->record.va + next * 4096 - va;
            result = (char *)m->host + (m->record.offset % vm_page_size) +
                     (va - m->record.va);
            break;
        }
        /* A primary-RAM view ends before the next live external page. */
        while (page < pages && !m->live[page]) page++;
        if (page < pages) {
            uint64_t distance = m->record.va + page * 4096 - va;
            if (distance < contiguous) contiguous = distance;
        }
    }
    if (avail) *avail = contiguous;
    hl_file_mmap_unlock();
    return result;
}

int hl_file_mmap_attach_fd(int fd, int backing) {
    int rc = -1;
    pthread_mutex_lock(&fd_lock);
    if (fd >= 0 && fd < FD_TABLE_SIZE && fd_table[fd].type == FD_REGULAR) {
        int host = fd_table[fd].host_fd;
        struct stat original, actual;
        if ((fcntl(backing, F_GETFL) & O_ACCMODE) == O_RDWR &&
            fstat(host, &original) == 0 && S_ISREG(original.st_mode) &&
            fstat(backing, &actual) == 0 &&
            original.st_dev == actual.st_dev && original.st_ino == actual.st_ino) {
            hl_open_file_t *of = fd_table[fd].of;
            if (!of) {
                int mode = fcntl(host, F_GETFL);
                of = hl_open_file_create(FD_REGULAR, &hl_fd_ops_host_file,
                                         mac_to_linux_status_flags(mode), NULL);
                if (of) {
                    hl_descriptor_t *desc = hl_descriptor_create(of, host,
                        fd_table[fd].linux_flags & LINUX_O_CLOEXEC,
                        FD_REGULAR, NULL);
                    if (desc) {
                        fd_table[fd].of = of;
                        fd_table[fd].desc = desc;
                    } else {
                        hl_open_file_release(of);
                        of = NULL;
                    }
                }
            }
            if (of) {
                if (of->mmap_fd < 0) {
                    fcntl(backing, F_SETFD, FD_CLOEXEC);
                    of->mmap_fd = backing;
                    backing = -1;
                }
                rc = 0;
                hl_trace(HL_TRACE_FD, "shared mmap backing attached gfd=%d inode=%llu",
                         fd, (unsigned long long)actual.st_ino);
            }
        }
    }
    pthread_mutex_unlock(&fd_lock);
    if (backing >= 0) close(backing);
    return rc;
}

int hl_file_mmap_export_fd(int fd, int *copy) {
    int rc = 0;
    *copy = -1;
    pthread_mutex_lock(&fd_lock);
    if (fd >= 0 && fd < FD_TABLE_SIZE && fd_table[fd].of &&
        fd_table[fd].of->mmap_fd >= 0) {
        *copy = fcntl(fd_table[fd].of->mmap_fd, F_DUPFD_CLOEXEC, 0);
        if (*copy < 0) rc = (int)linux_errno();
    }
    pthread_mutex_unlock(&fd_lock);
    return rc;
}

void hl_file_mmap_prepare_fd(int fd) {
    int host = fd_to_host(fd);
    if (host < 0 || fd_table[fd].type != FD_REGULAR ||
        (fcntl(host, F_GETFL) & O_ACCMODE) != O_RDONLY) return;
    struct stat st;
    char path[LINUX_PATH_MAX];
    if (fstat(host, &st) < 0 || !S_ISREG(st.st_mode) ||
        fcntl(host, F_GETPATH, path) < 0) return;
    int backing = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (backing >= 0) (void)hl_file_mmap_attach_fd(fd, backing);
}

static int64_t mmap_locked(guest_t *g, uint64_t va, uint64_t length,
                           int prot, int fd, uint64_t offset, int anonymous) {
    if (va + length > g->mmap_limit || va + length < va ||
        offset > INT64_MAX || length > INT64_MAX - offset)
        return -LINUX_ENOMEM;
    /* Reserve room for the new VMA before replacing any live pages.
     * A fixed overlay can split a VMA or remove existing ones. */
    if (g->nregions >= GUEST_MAX_REGIONS - 1) {
        int needed = g->nregions + 1;
        for (int i = 0; i < g->nregions; i++) {
            const guest_region_t *v = &g->regions[i];
            if (v->start >= va && v->end <= va + length) needed--;
            if (v->start < va && v->end > va + length) needed++;
        }
        if (needed > GUEST_MAX_REGIONS) return -LINUX_ENOMEM;
    }
    hl_file_map_record_t r = {
        .va = va, .length = length, .offset = offset,
        .map_size = host_align(length + offset % vm_page_size),
    };
    int backing = -1;
    if (anonymous) {
        char dir[LINUX_PATH_MAX];
        if (!confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir)))
            return -LINUX_ENOMEM;
        char path[LINUX_PATH_MAX] = "";
        if (snprintf(path, sizeof(path), "%shl-shared-XXXXXX", dir) >=
            (int)sizeof(path)) return -LINUX_ENAMETOOLONG;
        backing = mkstemp(path);
        if (backing < 0) return linux_errno();
        unlink(path);
        fcntl(backing, F_SETFD, FD_CLOEXEC);
        if (ftruncate(backing, (off_t)length) < 0) {
            int64_t err = linux_errno();
            close(backing);
            return err;
        }
    }
    int video = !anonymous && fd >= 0 && fd < FD_TABLE_SIZE &&
                fd_table[fd].type == FD_VIDEO;
    if (video) {
        backing = hl_video_map(fd, offset, length);
        if (backing < 0) return backing;
    }
    int hfd = backing >= 0 ? backing : fd_to_host(fd);
    if (hfd < 0) return -LINUX_EBADF;
    struct stat st;
    int mode = fcntl(hfd, F_GETFL);
    if (mode < 0 || fstat(hfd, &st) < 0) {
        int64_t err = linux_errno();
        if (backing >= 0) close(backing);
        return err;
    }
    int copy;
    if ((mode & O_ACCMODE) == O_RDONLY) {
        /* HVF cannot pin MAP_SHARED from an O_RDONLY file description.
         * Reopen only the same inode for its internal backing handle.
         * Guest permissions still come from the original descriptor and
         * Stage-2 remains read-only. Never substitute a private snapshot. */
        int rc = hl_file_mmap_export_fd(fd, &copy);
        if (rc < 0) return rc;
        if (copy < 0 && st.st_nlink) {
            hl_file_mmap_prepare_fd(fd);
            rc = hl_file_mmap_export_fd(fd, &copy);
            if (rc < 0) return rc;
        }
        if (copy < 0) {
            hl_trace(HL_TRACE_PROC,
                     "shared mmap readonly backing unavailable gfd=%d links=%u",
                     fd, (unsigned)st.st_nlink);
            if (backing >= 0) close(backing);
            return -LINUX_EOPNOTSUPP;
        }
    } else {
        copy = fcntl(hfd, F_DUPFD_CLOEXEC, 0);
    }
    int64_t err = linux_errno();
    if (backing >= 0) close(backing);
    if (copy < 0) return err;
    if (!video && !S_ISREG(st.st_mode)) { close(copy); return -LINUX_ENODEV; }
    r.writable = (mode & O_ACCMODE) == O_RDWR;
    if ((mode & O_ACCMODE) == O_WRONLY ||
        ((prot & LINUX_PROT_WRITE) && !r.writable)) {
        close(copy);
        return -LINUX_EACCES;
    }
    if (prot & LINUX_PROT_EXEC) { close(copy); return -LINUX_EOPNOTSUPP; }
    r.ipa = find_ipa(g, g->mmap_limit, r.map_size);
    if (!r.ipa) { close(copy); return -LINUX_ENOMEM; }
    hl_file_map_t *fresh = create_map(g, &r, copy, NULL);
    if (!fresh) return -LINUX_ENOMEM;
    int rc = munmap_locked(g, va, va + length);
    if (rc < 0) goto fail;
    int perms = prot == 0 ? 0 : MEM_PERM_R |
                ((prot & LINUX_PROT_WRITE) ? MEM_PERM_W : 0);
    if (guest_remap_pages(g, va, va + length,
                          r.ipa + offset % vm_page_size, perms) < 0) {
        rc = -LINUX_ENOMEM;
        goto fail;
    }
    guest_region_remove(g, va, va + length);
    guest_region_add(g, va, va + length, prot,
                     LINUX_MAP_SHARED | (anonymous ? LINUX_MAP_ANONYMOUS : 0),
                     offset, NULL);
    insert_map(g, fresh);
    hl_trace(HL_TRACE_PROC,
             "mmap shared va=0x%llx len=0x%llx off=0x%llx writable=%d",
             (unsigned long long)va, (unsigned long long)length,
             (unsigned long long)offset, r.writable);
    return (int64_t)va;
fail:
    release_map(g, fresh);
    return rc;
}

static int64_t msync_locked(guest_t *g, uint64_t start, uint64_t length, int flags) {
    if ((start & 4095) || (flags & ~7) || (flags & 1 && flags & 4))
        return -LINUX_EINVAL;
    if (length > UINT64_MAX - start) return -LINUX_ENOMEM;
    for (hl_file_map_t *m = g->file_maps; m; m = m->next) {
        if (start < m->record.va + m->record.length &&
            m->record.va < start + length) {
            int mf = flags & 1 ? MS_ASYNC : MS_SYNC;
            if (flags & 2) mf |= MS_INVALIDATE;
            if (msync(m->host, m->record.map_size, mf) < 0)
                return linux_errno();
        }
    }
    return 0;
}

int64_t hl_file_mmap(guest_t *g, uint64_t va, uint64_t length,
                     int prot, int fd, uint64_t offset, int anonymous) {
    hl_file_mmap_lock();
    int64_t rc = mmap_locked(g, va, length, prot, fd, offset, anonymous);
    if (rc < 0)
        hl_trace(HL_TRACE_PROC,
                 "shared mmap failed va=0x%llx len=0x%llx prot=%d fd=%d off=0x%llx error=%lld",
                 (unsigned long long)va, (unsigned long long)length, prot,
                 fd, (unsigned long long)offset, (long long)rc);
    hl_file_mmap_unlock();
    return rc;
}

int hl_file_munmap(guest_t *g, uint64_t start, uint64_t end) {
    hl_file_mmap_lock();
    int rc = munmap_locked(g, start, end);
    hl_file_mmap_unlock();
    return rc;
}

int64_t hl_file_msync(guest_t *g, uint64_t start, uint64_t length, int flags) {
    hl_file_mmap_lock();
    int64_t rc = msync_locked(g, start, length, flags);
    hl_file_mmap_unlock();
    return rc;
}

int hl_file_mmap_import(guest_t *g, const hl_file_map_record_t *record,
                        int fd, const unsigned char *live) {
    hl_file_mmap_lock();
    hl_file_map_t *m = create_map(g, record, fd, live);
    if (m) insert_map(g, m);
    hl_file_mmap_unlock();
    return m ? 0 : -1;
}
